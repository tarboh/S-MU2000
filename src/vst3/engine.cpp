// license:BSD-3-Clause

#include "engine.h"

#include "mu2000.h"
#include "bootcache.h"
#include "voicecache.h"
#include "nvram.h"
#include "smartmedia.h"
#include "ui/xg_state.h"
#include "xg/native_driver.h"
#include "ui/xg_ui.h"
#include "ui/fc_banks.h"
#include "ui/fm_banks.h"
#include "ui/harm_banks.h"
#include "ui/user_boards.h"

#include "compat/paths.h"
#include "compat/platform.h"
#include "rom_search.h"
#include "roms_dir.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace smu2000 {
namespace vst3 {

namespace {

// ---- プラグイン本体（DLL）の置かれている場所
//
// The OS answers now come from compat/paths.h: where this image lives, what
// the environment says, and where the per-user settings directory is. Only the
// search order below is this file's business.
//
// What counts as a ROM directory comes from roms_dir.h, which the AUv3's
// container app also uses to put a set in place. It asks for the whole set
// (the program ROM and the four wave ROMs), not just a program ROM: a
// half-copied directory must not shadow a complete one, since the search stops
// at the first hit and a partial one cannot play anything.

// ---- 記録。画面が無いので、うまくいかなかったときはここを見てもらう

std::string log_path()
{
	// The same per-user directory the GUI keeps gui.ini and panel.txt in
	const std::string dir = smu2000::ensure_config_dir();
	return dir.empty() ? std::string() : smu2000::join(dir, "log.txt");
}

void logf(const char *fmt, ...)
{
	static const std::string path = log_path();
	if (path.empty())
		return;
	const bool fresh = !smu2000::is_file(path);
	std::FILE *f = std::fopen(path.c_str(), "ab");
	if (!f)
		return;
	if (fresh)
		std::fwrite("\xef\xbb\xbf", 1, 3, f);   // UTF-8 の印。無いと化けて読まれる
	std::fprintf(f, "%s  ", smu2000::local_time().c_str());
	va_list ap;
	va_start(ap, fmt);
	std::vfprintf(f, fmt, ap);
	va_end(ap);
	std::fputc('\n', f);
	std::fclose(f);
}

// ROM 置き場を探す（順番は src/rom_search.h。gui と同じ）。見つかった場所を返す。無ければ空で、
// 探した場所が tried に入る。The address of a function in this image is what locates the image:
// a module handle on Windows, the Mach-O header on macOS
std::string find_roms(std::string &tried)
{
	const std::string dir = smu2000::module_dir(reinterpret_cast<const void *>(&logf));
	return smu2000::find_roms(dir, false, tried);
}

} // namespace


// ---- 読み込んだ ROM の使い回し。
// 誰も使わなくなったら消えるよう、控えは weak_ptr で持つ

namespace {

struct rom_set {
	mu2000::u8rom  prog, wave;
	mu2000::u16rom sintab;
	mu2000::u8rom  font;
	std::string    warn;
};

std::mutex             g_rom_mutex;
std::string            g_rom_dir;
std::weak_ptr<rom_set> g_roms;

// 生きている engine（park_all が止める）
std::mutex           g_live_mutex;
std::vector<engine *> g_live;

} // namespace


engine::engine()
{
	build_table();
	for (std::vector<uint8_t> &p : m_pending)
		p.reserve(4096);
	std::lock_guard<std::mutex> lock(g_live_mutex);
	g_live.push_back(this);
}

void engine::park()
{
	std::lock_guard<std::mutex> lock(m_park_mutex);
	// 起動の途中なら打ち切る。打ち切ったら、次の start でやり直せるようにしておく
	if (m_thread.joinable()) {
		m_abort.store(true, std::memory_order_relaxed);
		m_thread.join();
		m_abort.store(false, std::memory_order_relaxed);
		if (state() == status::loading)
			m_boot_once.store(false, std::memory_order_release);
	}
	if (m_mu && m_mu->threaded()) {
		m_mu->set_threaded(false);
		m_parked = true;
	}
}

void engine::unpark()
{
	std::lock_guard<std::mutex> lock(m_park_mutex);
	if (m_parked && m_mu)
		m_mu->set_threaded(m_threaded);
	m_parked = false;
}

void engine::park_all()
{
	std::lock_guard<std::mutex> lock(g_live_mutex);
	for (engine *e : g_live)
		e->park();
}

engine::~engine()
{
	{
		std::lock_guard<std::mutex> lock(g_live_mutex);
		g_live.erase(std::remove(g_live.begin(), g_live.end(), this), g_live.end());
	}
	m_abort.store(true, std::memory_order_relaxed);
	if (m_thread.joinable())
		m_thread.join();
	// 音声スレッドはもう回っていない。覚えた写し取りを残す（次に挿したときに使う）
	if (m_mu && m_mu->native_engine() && m_voicecache)
		smu2000::voicecache::save(*m_mu, smu2000::voicecache::key(*m_mu));
	// SmartMedia に書いたものをその場で残す
	if (m_mu && !card_path().empty()) {
		std::vector<smartmedia::block> blocks;
		m_mu->card().take_dirty_blocks(blocks);
		std::string err;
		if (!smartmedia::write_blocks(card_path(), blocks, err))
			log_line(err.c_str());
	}
	m_mu.reset();
}

std::string engine::message() const
{
	return state() == status::loading ? std::string("起動中") : m_message;
}

void engine::trace(const char *what, const void *self, long long a, long long b)
{
#if defined(_WIN32)
	const unsigned long tid = GetCurrentThreadId();
#else
	const unsigned long tid = 0;
#endif
	logf("host: %s [%p] %lld %lld (thread %lu)", what, self, a, b, tid);
}

void engine::log_line(const char *text)
{
	logf("%s", text);
}

void engine::start()
{
	// 起動は 1 度だけ（m_boot_once）。2 度 boot を走らせると、動き出した
	// 機械 m_mu を差し替えて音声スレッドが半分できた機械を触ってしまう。
	// 終わりを待つのは wait_ready の仕事
	if (m_boot_once.exchange(true, std::memory_order_acq_rel))
		return;
	m_thread = std::thread([this] { boot(); });
}

void engine::restart()
{
	std::lock_guard<std::mutex> park(m_park_mutex);
	if (state() != status::ready || !m_mu || m_restarting.exchange(true, std::memory_order_acq_rel))
		return;
	// 前の起動（か、前の入れ直し）のスレッドはもう終わっている。片付けてから使い回す
	if (m_thread.joinable())
		m_thread.join();
	m_thread = std::thread([this] {
		{
			// 機械を握っている間、音声スレッドは無音を返す（fill の try_lock）
			std::lock_guard<std::mutex> lock(m_machine);
			m_state.store(status::loading, std::memory_order_release);
			ui::driver::publish_message(m_bridge, "MU2000 起動し直し中");
			logf("電源を入れ直す（ボード %s）", m_mu->virtual_board_any() ? "あり" : "なし");
			// firmware を走らせない口は、起動し切ってから入れ直す（起動の途中で細く回すと立ち上がりきらない）
			const int native = m_mu->native_engine();
			if (native)
				m_mu->set_native_engine(0);
			// 起動の写し（bootcache）は使わない。ボードを見つけるところ（Checking PLG）を firmware に通らせる
			m_mu->reset();
			const auto t0 = std::chrono::steady_clock::now();
			const int64_t limit = int64_t(30.0 * NATIVE_RATE);
			int64_t i = 0;
			bool up = false;
			for (; i < limit; i++) {
				if (!(i & 4095) && m_abort.load(std::memory_order_relaxed))
					break;
				if (m_mu->midi_ready()) {
					up = true;
					break;
				}
				s32 l = 0, r = 0;
				m_mu->run_sample(l, r);
			}
			if (m_abort.load(std::memory_order_relaxed)) {
				m_restarting.store(false, std::memory_order_release);
				return;                          // 外されるところ。状態は「起動中」のまま
			}
			if (!up) {
				m_message = "MU2000 が起動しなかった";
				logf("%s", m_message.c_str());
				m_state.store(status::failed, std::memory_order_release);
				m_restarting.store(false, std::memory_order_release);
				return;
			}
			if (native)
				m_mu->set_native_engine(native);
			logf("入れ直し: 音 %.2f 秒ぶん / 実時間 %.2f 秒", double(i) / NATIVE_RATE,
			     std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
			m_state.store(status::ready, std::memory_order_release);
			ui::driver::publish_now(*m_mu, m_bridge, true, nullptr);
		}
		m_restarting.store(false, std::memory_order_release);
	});
}

bool engine::wait_ready(int ms)
{
	start();
	const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
	while (state() == status::loading) {
		if (std::chrono::steady_clock::now() >= limit)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
	}
	return true;
}

void engine::boot()
{
	std::string tried;
	const std::string dir = find_roms(tried);
	if (dir.empty()) {
		m_message = "ROM が見つからない。探した場所:\n" + tried +
		            "環境変数 S_MU2000_ROMS で場所を指定できる";
		logf("ROM が見つからない。探した場所:\n%s", tried.c_str());
		ui::driver::publish_message(m_bridge, "ROM が見つからない");
		m_state.store(status::failed, std::memory_order_release);
		return;
	}
	// Paths are code-page bytes on Windows (they go to fopen); log.txt and the
	// on-screen message are UTF-8, so a non-ASCII folder name came out garbled
	const std::string dir_shown = smu2000::ansi_to_utf8(dir);
	logf("ROM: %s", dir_shown.c_str());
	ui::driver::publish_message(m_bridge, "ROM 読み込み中");

	std::unique_ptr<mu2000> mu = std::make_unique<mu2000>();
	std::string warn;
	{
		// ROM は読むだけなので、この DLL の中で 1 組あればいい。
		// トラックごとに挿されると 36MB × 枚数になってしまう
		std::lock_guard<std::mutex> lock(g_rom_mutex);
		std::shared_ptr<rom_set> shared;
		if (g_rom_dir == dir)
			shared = g_roms.lock();

		if (shared) {
			mu->set_program_rom(shared->prog);
			mu->set_wave_rom(shared->wave);
			mu->set_sintab_rom(shared->sintab);
			mu->set_lcd_font(shared->font);
			warn = shared->warn;
			logf("ROM は読み込み済みのものを借りた");
		} else {
			if (!mu->load_program(smu2000::join(dir, "mu2000_flash.bin")) ||
			    !mu->load_wave(smu2000::join(dir, "dump"))) {
				m_message = mu->error();
				logf("%s", m_message.c_str());
				mu.reset();
				m_state.store(status::failed, std::memory_order_release);
				return;
			}
			if (!mu->load_sintab(smu2000::join(dir, "standin/sin-table.bin"))) {
				warn = mu->error();
				logf("警告: %s", warn.c_str());
			}
			// LCD の字の絵。無くても音は出るが、画面に何も映らなくなる
			if (!mu->load_lcd_font(smu2000::join(dir, "hd44780u_b04.bin")) &&
			    !mu->load_lcd_font(smu2000::join(dir, "standin/hd44780u_b04.bin")))
				logf("警告: %s", mu->error().c_str());
			shared = std::make_shared<rom_set>();
			shared->prog   = mu->program_rom();
			shared->wave   = mu->wave_rom();
			shared->sintab = mu->sintab_rom();
			shared->font   = mu->lcd_font();
			shared->warn   = warn;
			g_rom_dir = dir;
			g_roms    = shared;
		}
		// 借り手が 1 人でも生きている限り、次の人も借りられる
		m_roms = shared;
	}

	// SWP30 のスレーブを別スレッドで回すか。既定は回す（挿した枚数が論理コアの 1/4 を超えたら自動で 1 本）。
	// DAW の中では、DAW が管理しない糸が 1 本増える。嫌う DAW や、自分でコアを割り振りたい人のために、
	// %LOCALAPPDATA%\S-MU2000\plugin.ini に threaded=0 と書けば 1 本で回す
	bool threaded = true;
	// MIDI IN の口 C・D（パート 33-64）は実機では USB だけの口で、firmware は
	// HOST SELECT が USB のときしか通さない。**既定は USB**（実機を PC に繋ぐときと
	// 同じ姿）。A・B も USB 側を通り、バイトの届き方が DIN の 31250bps から
	// 実機の USB の速さになる。plugin.ini に usb=0 と書けば DIN に戻る
	bool usb = true;
	// エフェクトを C++ で鳴らす軽量モード（doc/native-dsp.md）。0 切 / 1 エフェクトだけ /
	// 2 MEG を回さない。**実機と同じ音にはならない**ので既定は切
	int native_fx = 0;
	// **firmware を走らせない口**（doc/native-engine.md）。鍵・つまみを自分でさばき、
	// SH-2 は必要なときだけ回す。2.3〜2.9 倍軽い。plugin.ini に native_engine=1 で入る
	int native_engine = 0;
	// **写し取りを 1 音もしない道**（段 4）。式だけでレジスタを組む。
	// 試験はこの道で回していて、押鍵のレジスタは 48/49 で一致する
	int nocal = 0;
	int cal = 0;          // cal=1 で写し取りの道に戻す（既定は式だけ。6.223）
	// 写し取りをファイルに残す（voicecache.h）。経路の印が付いているので
	// 別の曲の写しが混ざっても安全。plugin.ini の voicecache=0 で切る
	int voicecache = 0;
	int ch10_drums = -1;  // absent: keep the environment default
	// 実物の直列速度（DIN 31250bps / USB の実機相当）で firmware に届けるか。
	// **既定は実物と同じ速さ** — 実機の間隔をそのまま出すのがこの project の
	// 狙いなので、速い方は選んで入れるもの。plugin.ini に fast_midi=1 と
	// 書くと、口では順番だけ保って速く渡す（gui / live の --fast-midi と同じ）。
	// 再生頭の 1,000 個越えのパート設定の洪水は、Automation の種
	// （automation_host.h の seed_values）で直列に載せる前に弾く
	int fast_midi = 0;
	// Log whether plugin.ini was found, and where
	const std::string ini_dir = smu2000::config_dir();
	bool ini_found = false;
	if (ini_dir.empty())
		logf("plugin.ini: settings folder unknown (%%LOCALAPPDATA%% is empty), not read");
	if (!ini_dir.empty())
		if (std::FILE *f = std::fopen(smu2000::join(ini_dir, "plugin.ini").c_str(), "rb")) {
			ini_found = true;
			char line[256];
			while (std::fgets(line, sizeof(line), f)) {
				if (!std::strncmp(line, "threaded=", 9))
					threaded = line[9] != '0';
				if (!std::strncmp(line, "usb=", 4))
					usb = line[4] != '0';
				if (!std::strncmp(line, "native_fx=", 10))
					native_fx = std::atoi(line + 10);
				if (!std::strncmp(line, "native_engine=", 14))
					native_engine = std::atoi(line + 14);
				if (!std::strncmp(line, "nocal=", 6))
					nocal = std::atoi(line + 6);
				// **写し取りの道に戻す**（既定は式だけの道。6.223）
				if (!std::strncmp(line, "cal=", 4))
					cal = std::atoi(line + 4);
				if (!std::strncmp(line, "voicecache=", 11))
					voicecache = std::atoi(line + 11);
				if (!std::strncmp(line, "fast_midi=", 10))
					fast_midi = std::atoi(line + 10);
				if (!std::strncmp(line, "ch10_drums=", 11))
					ch10_drums = std::atoi(line + 11);
				m_voicecache = voicecache != 0;
			}
			std::fclose(f);
		}
	if (!ini_dir.empty() && !ini_found)
		logf("plugin.ini: %s not found (using defaults)", smu2000::join(ini_dir, "plugin.ini").c_str());
	// A native_engine request made before boot (DAW state or menu) overrides the ini value
	if (const int want = m_want_native.load(std::memory_order_relaxed); want >= 0) {
		native_engine = want;
		logf("native_engine=%d requested before boot (DAW state or menu); plugin.ini value not used", want);
	}
	// 一覧やエディタで音色の名前と楽器の絵を利用者の ROM から読む（xg/voices.h）。
	// gui.exe と同じ
	ui::xgui::set_voice_rom(mu->program_rom());
	mu->set_usb_host(usb);
	logf(usb ? "MIDI は USB の口（A-D の 64 パート）" : "plugin.ini: usb=0（DIN の口 A・B だけ）");
	mu->set_fast_midi(fast_midi != 0);
	if (ch10_drums >= 0)
		mu->set_ch10_drums(ch10_drums == 1);
	if (fast_midi)
		logf("plugin.ini: fast_midi=1（実物より速く直列に流す。実機と同じ間隔ではなくなる）");
	mu->set_threaded(threaded);
	m_threaded = threaded;
	if (!threaded)
		logf("plugin.ini: threaded=0（スレーブを別スレッドにしない）");
	if (native_fx > 2)
		native_fx = 2;
	if (native_fx > 0)
		m_fx_mode.store(native_fx, std::memory_order_relaxed);
	// A request made before boot (menu or DAW state) overrides the ini value
	if (m_want_nfx.load(std::memory_order_acquire) < 0) {
		if (native_fx) {
			mu->set_native_fx(native_fx);
			logf(native_fx >= 2 ? "plugin.ini: native_fx=2（MEG を回さず C++ のエフェクトで鳴らす）"
			                    : "plugin.ini: native_fx=1（C++ のエフェクトを足す）");
		}
		m_native_fx.store(native_fx, std::memory_order_relaxed);
	}
	// gui / live が残した設定で起動する。**読むだけで書かない。**VST3 の中で
	// 変えたものは DAW のプロジェクトに残るし、何枚も挿されたときに
	// 同じファイルを取り合わずに済む
	if (nvram::load(*mu))
		logf("設定: %s", smu2000::ansi_to_utf8(nvram::path(*mu)).c_str());

	// 鍵は起動に使うワーク RAM も混ぜるので、reset() の前に作る
	const u64 boot_key = bootcache::key(*mu);
	mu->reset();

	// 前に起動し切った姿を取ってあれば、そこから始める（bootcache.h）。
	// 回した結果と 1 ビットも違わないので音は同じで、DAW に何枚挿しても
	// そのたびに黙ることが無くなる。
	// **reset() のあとで読むこと**（タイマが揃っていないと形が合わない）
	if (bootcache::load(*mu, boot_key)) {
		logf("起動: 前の写しから（%s）", smu2000::ansi_to_utf8(bootcache::path(boot_key)).c_str());
		if (native_engine) {
			mu->set_native_engine(native_engine);
			m_native_engine.store(native_engine);
			logf("plugin.ini: native_engine=1（SH-2 は要るときだけ回す）");
			if (voicecache && smu2000::voicecache::load(*mu, smu2000::voicecache::key(*mu)))
				logf("写し取り: %d 音色を前の写しから", int(mu->native_cal_count()));
		}
		if (nocal) {
			xg::native_driver::set_nocal(true);
			logf("plugin.ini: nocal=1（写し取りを 1 音もしない。いまの既定）");
		}
		if (cal) {
			xg::native_driver::set_nocal(false);
			logf("plugin.ini: cal=1（写し取りの道に戻す）");
		}
		m_mu = std::move(mu);
		m_message = warn.empty() ? std::string("ROM: ") + dir_shown
		                         : std::string("ROM: ") + dir_shown + "\n警告: " + warn;
		m_state.store(status::ready, std::memory_order_release);
		ui::driver::publish_now(*m_mu, m_bridge, true, nullptr);
		return;
	}

	ui::driver::publish_message(m_bridge, "MU2000 起動中");

	// 起動を待つ。ここを待たずに MIDI を流すと音色指定が全部捨てられる
	const auto t0 = std::chrono::steady_clock::now();
	const int64_t limit = int64_t(30.0 * NATIVE_RATE);
	int64_t i = 0;
	for (; i < limit; i++) {
		if (!(i & 4095) && m_abort.load(std::memory_order_relaxed)) {
			return;
		}
		if (mu->midi_ready())
			break;
		s32 l = 0, r = 0;
		mu->run_sample(l, r);
	}
	if (i >= limit) {
		m_message = "MU2000 が起動しなかった（ROM が壊れている可能性）";
		logf("%s", m_message.c_str());
		mu.reset();
		m_state.store(status::failed, std::memory_order_release);
		return;
	}

	// Run past midi_ready until the firmware settles: at midi_ready the LCD
	// still shows the mid-boot transient, and that frame is what the snapshot
	// keeps. A host that never renders would show the restored transient
	// forever, so only save once the steady screen is up
	for (int64_t j = 0; j < int64_t(2.0 * NATIVE_RATE); j++) {
		if (!(j & 4095) && m_abort.load(std::memory_order_relaxed)) {
			return;
		}
		s32 l = 0, r = 0;
		mu->run_sample(l, r);
	}

	const double wall = std::chrono::duration<double>(
	    std::chrono::steady_clock::now() - t0).count();
	logf("起動: 音 %.2f 秒ぶん / 実時間 %.2f 秒", double(i) / NATIVE_RATE, wall);
	// 次からはここまでを飛ばせるように残す
	if (bootcache::save(*mu, boot_key))
		logf("起動の写しを残した: %s", smu2000::ansi_to_utf8(bootcache::path(boot_key)).c_str());

	if (native_engine) {
		mu->set_native_engine(native_engine);
		// Record the engine, as the boot-cache path does (the list's "Engine:" reads this)
		m_native_engine.store(native_engine);
		logf("plugin.ini: native_engine=1（SH-2 は要るときだけ回す）");
		if (voicecache && smu2000::voicecache::load(*mu, smu2000::voicecache::key(*mu)))
			logf("写し取り: %d 音色を前の写しから", int(mu->native_cal_count()));
	}
	m_mu = std::move(mu);
	m_message = warn.empty() ? std::string("ROM: ") + dir_shown
	                         : std::string("ROM: ") + dir_shown + "\n警告: " + warn;
	// A restore that arrived before the machine came up is kept in
	// m_deferred_state and applied by the first fill() (apply_deferred_state),
	// which is also where the m_machine lock is already held
	m_state.store(status::ready, std::memory_order_release);
	ui::driver::publish_now(*m_mu, m_bridge, true, nullptr);
}


// ---- 標本化周波数の変換

void engine::build_table()
{
	m_tab.resize(size_t(HALF) * STEPS + 2);
	for (size_t k = 0; k < m_tab.size(); k++) {
		const double d = double(k) / STEPS;             // 中心からの距離
		const double x = M_PI * d;
		const double sinc = (k == 0) ? 1.0 : std::sin(x) / x;
		// ブラックマン窓。TAPS 本で阻止域 -74dB くらい
		const double t = (d + HALF) / double(TAPS);
		const double w = 0.42 - 0.5 * std::cos(2.0 * M_PI * t)
		                      + 0.08 * std::cos(4.0 * M_PI * t);
		m_tab[k] = float(sinc * w);
	}
}

void engine::set_output_rate(double rate)
{
	// 変換器の入れ物を作り直すので、音声スレッドと重ならないようにする
	std::lock_guard<std::mutex> lock(m_machine);
	if (rate <= 0.0)
		rate = NATIVE_RATE;
	m_direct = std::fabs(rate - NATIVE_RATE) < 1e-6;
	m_step   = NATIVE_RATE / rate;
	// 上へ変換するときは入力のナイキストまで通す。
	// 下へ変換するときは出力のナイキストで切らないと折り返す
	m_cutoff = std::min(1.0, rate / NATIVE_RATE) * 0.955;
	// 音源側は「必要な先の音」をその場で作れるので、変換に先読みの遅れは無い
	m_latency = 0;
	m_in_rs.configure(rate, NATIVE_RATE);
	m_in_w = m_in_r = 0;
	flush_resampler();
	m_cpu_meter.reset();
}

void engine::flush_resampler()
{
	std::memset(m_ring_l, 0, sizeof(m_ring_l));
	std::memset(m_ring_r, 0, sizeof(m_ring_r));
	m_written = 0;
	m_pos     = 0.0;
}

void engine::one_sample(float &l, float &r)
{
	s32 li = 0, ri = 0;
	// A/D INPUT。溜めが空なら無音（入力の変換器の先読みの分だけ、頭が少し欠ける）
	if (m_in_r != m_in_w) {
		// パネルの A/D INPUT のつまみ（bridge::ad_gain。等倍のときは触らない）
		const float g = m_bridge.ad_gain();
		if (g != 1.0f)
			m_mu->set_audio_input(ui::bridge::ad_scaled(m_in_q[m_in_r * 2], g), ui::bridge::ad_scaled(m_in_q[m_in_r * 2 + 1], g));
		else
			m_mu->set_audio_input(m_in_q[m_in_r * 2], m_in_q[m_in_r * 2 + 1]);
		m_in_r = (m_in_r + 1) & IN_MASK;
	} else {
		m_mu->set_audio_input(0, 0);
	}
	m_mu->run_sample(li, ri);
	// アナログの出口: 直流を切るのは音量より前（DAC のすぐ後ろ）。gui.exe の ui/engine.h と同じ
	const bool to_analog = m_analog.load(std::memory_order_relaxed);
	if (to_analog && !m_analog_was)
		m_dc.reset();
	m_analog_was = to_analog;
	if (to_analog) {
		li = s32(std::lrint(m_dc.run(0, li)));
		ri = s32(std::lrint(m_dc.run(1, ri)));
	}
	const float k = 1.0f / float(mu2000::DAC_FULL_SCALE);
	l = std::clamp(float(li) * k, -1.0f, 1.0f);
	r = std::clamp(float(ri) * k, -1.0f, 1.0f);
}


void engine::feed(uint8_t b, int port)
{
	if (port == mu2000::MIDI_PORTS)
		m_mu->board_midi_in(b);
	else
		m_drv.watch(b, m_mu->midi_in(b, port));
}

void engine::midi(const uint8_t *bytes, size_t n, int port)
{
	if (port < 0 || port > mu2000::MIDI_PORTS)
		port = 0;
	if (port == 0 && m_a_to_e.load(std::memory_order_relaxed))
		port = mu2000::MIDI_PORTS;
	const status s = state();
	if (s == status::failed)
		return;
	if (s == status::ready) {
		std::unique_lock<std::mutex> lock(m_machine, std::try_to_lock);
		if (lock.owns_lock()) {
			// **預かっている状態があれば、MIDI より先に戻す**（issue #51）。
			// VST2 の setChunk は起動を待たないので、起動中に戻された状態は
			// 最初の fill() の頭で戻していた。ところが起動が済んでから届いた MIDI は
			// fill() より先にここで流れるので、曲頭のリセットと音色の指定のあとに
			// 状態が丸ごと戻り、音色が消えていた（冷えた起動のときだけ）
			apply_deferred_state();
			// 溜まっていた分を先に流して、順番を保つ
			for (uint8_t b : m_pending[port])
				feed(b, port);
			m_pending[port].clear();
			for (size_t i = 0; i < n; i++)
				feed(bytes[i], port);
			return;
		}
	}
	// 起動待ちか、機械を他が使っている。落さず溜めて、fill が順番どおりに流す
	// （issue #19。あふれるようなら捨てる。上限は機械の溜めと同じ。mu2000.h）
	std::vector<uint8_t> &pending = m_pending[port];
	if (pending.size() + n > mu2000::MIDI_QUEUE_LIMIT)
		return;
	pending.insert(pending.end(), bytes, bytes + n);
}

void engine::all_notes_off(const uint16_t *mask, int ports)
{
	for (int port = 0; port < ports && port <= mu2000::MIDI_PORTS; port++)
		for (int ch = 0; ch < 16; ch++) {
			if (!((mask[port] >> ch) & 1))
				continue;
			const uint8_t msg[6] = { uint8_t(0xb0 | ch), 120, 0,
			                         uint8_t(0xb0 | ch), 123, 0 };
			midi(msg, sizeof(msg), port);
		}
}


// ホストの周波数の入力を 44100 に直して溜める。溢れる分は捨てる
void engine::push_input(const float *in_l, const float *in_r, int n)
{
	if (!in_l || n <= 0)
		return;
	if (!in_r)
		in_r = in_l;
	for (int at = 0; at < n;) {
		const int k = std::min(1024, n - at);
		m_in_stage.resize(size_t(k) * 2);
		for (int i = 0; i < k; i++) {
			m_in_stage[size_t(i) * 2]     = s16(std::lround(std::clamp(in_l[at + i], -1.0f, 1.0f) * 32767.0f));
			m_in_stage[size_t(i) * 2 + 1] = s16(std::lround(std::clamp(in_r[at + i], -1.0f, 1.0f) * 32767.0f));
		}
		m_in_rs.push(m_in_stage.data(), k);
		at += k;
		const int out = m_in_rs.output_available();
		if (out <= 0)
			continue;
		m_in_conv.resize(size_t(out) * 2);
		m_in_rs.pull(m_in_conv.data(), out);
		for (int i = 0; i < out; i++) {
			const int next = (m_in_w + 1) & IN_MASK;
			if (next == m_in_r)
				break;
			m_in_q[m_in_w * 2]     = s16(std::lround(std::clamp(m_in_conv[size_t(i) * 2], -1.0f, 1.0f) * 32767.0f));
			m_in_q[m_in_w * 2 + 1] = s16(std::lround(std::clamp(m_in_conv[size_t(i) * 2 + 1], -1.0f, 1.0f) * 32767.0f));
			m_in_w = next;
		}
	}
}

// Holds what pump_out() hands over. On overflow the oldest byte goes
void engine::tx_push(uint8_t v)
{
	const int next = (m_tx_w + 1) & TX_MASK;
	if (next == m_tx_r)
		m_tx_r = (m_tx_r + 1) & TX_MASK;
	m_tx[m_tx_w] = v;
	m_tx_w = next;
}

size_t engine::midi_out(uint8_t *dst, size_t max)
{
	if (!dst || !max)
		return 0;
	size_t n = 0;
	while (n < max && m_tx_r != m_tx_w) {
		dst[n++] = m_tx[m_tx_r];
		m_tx_r = (m_tx_r + 1) & TX_MASK;
	}
	return n;
}

void engine::fill(float *left, float *right, int n, const float *in_l, const float *in_r)
{
	if (n <= 0)
		return;
	// 非正規化数を 0 に丸める（軽量モード用。出るときに host の設定へ戻す）
	const smu2000::denormals_off no_denormals;
	// 音声スレッドは待たない。保存などで機械が使われていれば、この区間は無音
	std::unique_lock<std::mutex> lock(m_machine, std::try_to_lock);
	if (!lock.owns_lock() || state() != status::ready) {
		std::memset(left,  0, size_t(n) * sizeof(float));
		std::memset(right, 0, size_t(n) * sizeof(float));
		if (lock.owns_lock())
			push_input(in_l, in_r, n);
		return;
	}
	push_input(in_l, in_r, n);
	apply_deferred_state();
	// エフェクトとして挿された直後に 1 度だけ: A/D パートを鳴るようにする（engine.h の want_ad_through）。
	// XG の A/D パート 10 0n: 0B = 音量、0E = パン（1 = 左いっぱい、127 = 右いっぱい）
	if (m_ad_through.load(std::memory_order_acquire) && m_ad_through.exchange(false)) {
		static const u8 setup[4][9] = {
			{ 0xf0, 0x43, 0x10, 0x4c, 0x10, 0x00, 0x0b, 100, 0xf7 },
			{ 0xf0, 0x43, 0x10, 0x4c, 0x10, 0x01, 0x0b, 100, 0xf7 },
			{ 0xf0, 0x43, 0x10, 0x4c, 0x10, 0x00, 0x0e, 1, 0xf7 },
			{ 0xf0, 0x43, 0x10, 0x4c, 0x10, 0x01, 0x0e, 127, 0xf7 },
		};
		for (const auto &m : setup)
			for (u8 b : m)
				m_mu->midi_in(b, 0);
		log_line("エフェクトとして挿された: A/D パート 1・2 の音量を 100、パンを左右にした");
	}
	// **口の入切はここで**（gui.exe の ui/engine.h と同じ場所）
	// boot() が起動前の頼みをもう効かせていたら、同じ値で切り替え直さない
	// （set_native_engine は鳴っている音を離し、native の覚えを捨てる）
	if (const int want = m_want_native.exchange(-1); want >= 0) {
		if (want != m_mu->native_engine()) {
			m_mu->set_native_engine(want);
			logf(want ? "engine: native (SH-2 runs only when needed)" : "engine: firmware");
		}
		m_native_engine.store(want);
	}
	// Apply a pending C++ effects request
	if (const int want = m_want_nfx.exchange(-1, std::memory_order_acq_rel); want >= 0) {
		m_mu->set_native_fx(want);
		logf(want >= 2 ? "effects: C++ (MEG not run)" : want == 1 ? "effects: C++ (MEG also run)"
		                                                         : "effects: firmware (MEG)");
	}
	// Forward a changed workgroup want to the machine (holding m_machine)
	if (void *want = m_wg_want.load(std::memory_order_acquire); want != m_wg_sent) {
		m_mu->set_realtime_workgroup(want);
		m_wg_sent = want;
	}
	const auto cpu_t0 = std::chrono::steady_clock::now();

	m_drv.apply_buttons(*m_mu, m_bridge);
	m_drv.pump_midi(*m_mu, m_bridge);
	m_drv.pump_wheel(*m_mu, m_bridge);

	// 起動を待つ間に溜めた分。口 C・D も（前は A・B しか流さず、C・D はその口に次の MIDI が来るまで残っていた）
	for (int port = 0; port <= mu2000::MIDI_PORTS; port++) {
		for (uint8_t b : m_pending[port])
			feed(b, port);
		m_pending[port].clear();
	}

	if (m_direct) {
		for (int i = 0; i < n; i++)
			one_sample(left[i], right[i]);
		m_drv.pump_out(*m_mu, m_bridge, [this](u8 v) { tx_push(v); });
		m_drv.publish(*m_mu, m_bridge, u32(n), u32(NATIVE_RATE), true, nullptr);
		publish_load(cpu_t0, n, double(NATIVE_RATE));
		return;
	}

	for (int i = 0; i < n; i++) {
		const int64_t centre = int64_t(std::floor(m_pos));
		// 畳み込みに要る一番先のサンプルまで作る
		while (m_written <= centre + HALF) {
			float l, r;
			one_sample(l, r);
			m_ring_l[m_written & RMASK] = l;
			m_ring_r[m_written & RMASK] = r;
			m_written++;
		}

		double al = 0.0, ar = 0.0, sum = 0.0;
		for (int k = -HALF + 1; k <= HALF; k++) {
			const int64_t idx = centre + k;
			const double d  = std::fabs((m_pos - double(idx)) * m_cutoff);
			const double fx = d * STEPS;
			const size_t j  = size_t(fx);
			if (j + 1 >= m_tab.size())
				continue;
			const double t = fx - double(j);
			const double h = m_tab[j] + (m_tab[j + 1] - m_tab[j]) * t;
			al  += h * m_ring_l[idx & RMASK];
			ar  += h * m_ring_r[idx & RMASK];
			sum += h;
		}
		if (sum > 1e-9) { al /= sum; ar /= sum; }
		left[i]  = std::clamp(float(al), -1.0f, 1.0f);
		right[i] = std::clamp(float(ar), -1.0f, 1.0f);
		m_pos += m_step;
	}

	// firmware が MIDI OUT から送り出したもの（画面の問い合わせの返事）
	m_drv.pump_out(*m_mu, m_bridge, [this](u8 v) { tx_push(v); });
	m_drv.publish(*m_mu, m_bridge, u32(n), u32(NATIVE_RATE), true, nullptr);
	publish_load(cpu_t0, n, m_step > 0.0 ? double(NATIVE_RATE) / m_step : double(NATIVE_RATE));

	// 桁が落ちる前に原点を戻す。RING の倍数だけずらせば環の並びは変わらない
	if (m_pos > double(1 << 28)) {
		const int64_t base = (int64_t(m_pos) - HALF) & ~int64_t(RMASK);
		m_pos     -= double(base);
		m_written -= base;
	}
}



// ---- 状態の保存と復元
//
// どれも m_machine を取ってその場でやる。音声スレッドは取れない区間を無音にして待たない

// **重さと口を一覧に出す**。gui.exe は自分で音声を回しているので
// 出していたが、プラグインでもfill() にかかった時間で同じものが出せる
void engine::publish_load(std::chrono::steady_clock::time_point t0, int n, double rate)
{
	if (n <= 0 || rate <= 0.0)
		return;
	const double spent = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	// MIDI event splitting can make fill() as short as one sample. Accumulate
	// all such pieces by audio time so a small piece cannot become a fake
	// 100%+ CPU spike.
	if (m_cpu_meter.add(spent, double(n) / rate))
		m_bridge.set_cpu(float(m_cpu_meter.value()));
	m_bridge.set_engine(m_native_engine.load(std::memory_order_relaxed) ? 1 : 0);
}

void engine::apply_deferred_state()
{
	if (!m_deferred || state() != status::ready || !m_mu)
		return;
	restore(m_deferred_state.data(), m_deferred_state.size(), m_deferred_setup);
	m_deferred = false;
	m_deferred_state.clear();
	m_deferred_state.shrink_to_fit();
	m_deferred_setup.clear();
	m_deferred_setup.shrink_to_fit();
}

// **状態を戻したら、鳴っていた声を止める**（issue #51）。曲を鳴らしている途中で
// ホストを閉じると、鳴っている声ごと状態が保存され、次に開いたときにその音が
// 鳴りっぱなしになる（離しはもう来ない）。設定は戻したまま、全部の口・全チャンネルへ
// All Sound Off（CC120）と All Notes Off（CC123）を流して止める。firmware に
// 読ませるので、firmware の「押している音」の記録も一緒に消える。
// m_machine を持って呼ぶこと（midi() は取り直そうとするので使えない）
void engine::silence_restored()
{
	// 鳴っている声が無ければ何もしない。流すと MIDI の直列に並んで、すぐ後ろの曲頭が
	// 10ms ほど遅れる（止めてから保存した、ふつうの状態ではこうなる）
	if (m_mu->swpm().sounding_voices() + m_mu->swps().sounding_voices() == 0)
		return;
	log_line("戻した状態で声が鳴っていたので止めた（All Sound Off・All Notes Off）");
	for (int port = 0; port < mu2000::MIDI_PORTS; port++)
		for (int ch = 0; ch < 16; ch++) {
			const uint8_t msg[6] = { uint8_t(0xb0 | ch), 120, 0, uint8_t(0xb0 | ch), 123, 0 };
			for (uint8_t b : msg)
				m_drv.watch(b, m_mu->midi_in(b, port));
		}
}

bool engine::restore(const uint8_t *p, size_t n, const std::vector<uint8_t> &setup)
{
	// ボードを先に挿す（状態の firmware はボードを見つけたあと。apply_boards）
	if (!m_boards_to_apply.empty()) {
		apply_boards(m_boards_to_apply);
		m_boards_to_apply.clear();
	}
	std::string err = "機械まるごとの状態が入っていない";
	if (p && n && m_mu->load_state(p, n, err)) {
		silence_restored();
		return true;
	}
	if (p && n)
		log_line(("状態を読み戻せない: " + err).c_str());
	if (setup.empty())
		return false;
	// XG の値の控えを MIDI IN A に流す。音色とエフェクトの設定はこれで戻る
	char line[160];
	std::snprintf(line, sizeof(line), "代わりに XG の値の控え（%zu バイト）を流して戻す", setup.size());
	log_line(line);
	for (uint8_t b : setup)
		m_drv.watch(b, m_mu->midi_in(b, 0));
	return true;
}

// plugin.ini の load_state（既定 1）。状態はホストが起動より前に戻してくることがあり、
// boot() が plugin.ini を読むより先なので、ここで読む（たまにしか呼ばれない）
bool engine::load_state_allowed()
{
	const std::string local = smu2000::config_dir();
	if (local.empty())
		return true;
	std::FILE *f = std::fopen(smu2000::join(local, "plugin.ini").c_str(), "rb");
	if (!f)
		return true;
	bool allowed = true;
	char line[256];
	while (std::fgets(line, sizeof(line), f))
		if (!std::strncmp(line, "load_state=", 11))
			allowed = line[11] != '0';
	std::fclose(f);
	return allowed;
}

std::vector<uint8_t> engine::save_state()
{
	std::lock_guard<std::mutex> lock(m_machine);
	if (state() != status::ready || !m_mu) {
		// 起動が終わる前に保存されたら、戻す予定だった状態をそのまま返す
		return with_settings(m_deferred_state);
	}
	apply_deferred_state();
	return with_settings(m_mu->save_state());
}

// プラグインの設定（音の出口・口 A から E への回し・挿してあるボード。issue #221）は、機械の状態の**後ろ**に付ける。
// 機械の状態は読み終えた後ろを見ないので、前の版でもこのまま読める（付いたものは無視される）。
// 並び: 「名前=値」の行（UTF-8）、その長さ 4 バイト、印 8 バイト。知らない名前は読み飛ばす
static const uint8_t SETTINGS_MARK[8] = { 'S', 'M', 'U', 'p', 'l', 'u', 'g', '2' };

std::string engine::board_lines() const
{
	std::string out;
	if (!m_mu)
		return out;
	for (int slot = 0; slot < mu2000::PLG_SLOTS; slot++)
		if (const int kind = m_mu->virtual_board_kind(slot))
			out += "board" + std::to_string(slot) + "=" + std::to_string(kind) + "," + std::to_string(m_mu->virtual_board_part(slot)) + "\n";
	auto path = [&out](const char *key, const std::string &v) {
		if (!v.empty())
			out += std::string(key) + "=" + v + "\n";
	};
	path("dls", m_mu->board_dls_path());
	path("user", m_mu->user_board_path());
	path("fm", m_mu->fm_bank_path());
	path("harm", m_mu->harm_bank_path());
	for (int t = 0; t < mu2000::FC_BANKS; t++)
		path(("fc" + std::to_string(t)).c_str(), m_mu->fc_bank_path(t));
	return out;
}

// 行のとおりに挿す。ここに無い差込口は外す。m_machine を持って、機械の状態を戻す**前**に呼ぶ
// （保存した状態の firmware はボードを見つけたあとなので、起動し直さなくてもそのまま話せる）
void engine::apply_boards(const std::string &lines)
{
	int kind[mu2000::PLG_SLOTS] = {}, part[mu2000::PLG_SLOTS] = {};
	std::string dls, user, fm, harm, fc[mu2000::FC_BANKS];
	for (size_t at = 0; at < lines.size();) {
		size_t end = lines.find('\n', at);
		if (end == std::string::npos)
			end = lines.size();
		const std::string line = lines.substr(at, end - at);
		at = end + 1;
		const size_t eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		const std::string key = line.substr(0, eq), v = line.substr(eq + 1);
		if (key.size() == 6 && key.compare(0, 5, "board") == 0 && key[5] >= '0' && key[5] < char('0' + mu2000::PLG_SLOTS)) {
			const int slot = key[5] - '0';
			kind[slot] = std::atoi(v.c_str());
			const size_t comma = v.find(',');
			part[slot] = comma == std::string::npos ? slot : std::atoi(v.c_str() + comma + 1);
		} else if (key == "dls") {
			dls = v;
		} else if (key == "user") {
			user = v;
		} else if (key == "fm") {
			fm = v;
		} else if (key == "harm") {
			harm = v;
		} else if (key.size() == 3 && key.compare(0, 2, "fc") == 0 && key[2] >= '0' && key[2] < char('0' + mu2000::FC_BANKS)) {
			fc[key[2] - '0'] = v;
		}
	}
	std::string err;
	auto warn = [this](const char *what, const std::string &path, const std::string &why) {
		log_line((std::string(what) + ": " + why + "（" + path + "）").c_str());
	};
	if (!dls.empty() && dls != m_mu->board_dls_path() && !m_mu->load_board_dls(dls, err))
		warn("DLS のボード", dls, err);
	if (!user.empty() && user != m_mu->user_board_path()) {
		if (const auto bd = ui::user_boards::adopt(user, err))
			m_mu->set_user_board(bd, user);
		else
			warn("ボードのファイル", user, err);
	}
	if (!fm.empty() && fm != m_mu->fm_bank_path()) {
		if (const auto bk = ui::fm_banks::adopt(fm, err))
			m_mu->set_fm_bank(bk, fm);
		else
			warn("FM ボードの音色の組", fm, err);
	}
	if (!harm.empty() && harm != m_mu->harm_bank_path()) {
		if (const auto bk = ui::harm_banks::adopt(harm, err))
			m_mu->set_harm_bank(bk, harm);
		else
			warn("ハーモニックボードの音色の組", harm, err);
	}
	for (int t = 0; t < mu2000::FC_BANKS; t++)
		if (!fc[t].empty() && fc[t] != m_mu->fc_bank_path(t)) {
			if (const auto bk = ui::fc_banks::adopt(t, fc[t], err))
				m_mu->set_fc_bank(bk, fc[t], t);
			else
				warn("FC ボードの音色の組", fc[t], err);
		}
	// 外すのを先に（マルチパートのボードは 1 枚だけなので、別の差込口へ動かしたときに新しい方を外さない）
	for (int slot = 0; slot < mu2000::PLG_SLOTS; slot++)
		if (!kind[slot] && m_mu->virtual_board_kind(slot))
			m_mu->set_virtual_board(mu2000::VBOARD_NONE, 0, slot);
	int n = 0;
	for (int slot = 0; slot < mu2000::PLG_SLOTS; slot++)
		if (kind[slot]) {
			if (m_mu->virtual_board_kind(slot) != kind[slot] || m_mu->virtual_board_part(slot) != part[slot])
				m_mu->set_virtual_board(kind[slot], part[slot], slot);
			n++;
		}
	if (n)
		logf("状態に付いていたボード %d 枚を挿した", n);
}

std::vector<uint8_t> engine::with_settings(std::vector<uint8_t> blob)
{
	if (blob.empty())
		return blob;
	std::string text = std::string("analog=") + (analog() ? "1" : "0") + "\na_to_e=" + (a_to_e() ? "1" : "0") + "\n";
	// Only once the view has said (or a state did): an instance that never had its
	// window open keeps following plugin.ini
	if (const int l = m_list_on_open.load(std::memory_order_relaxed); l >= 0)
		text += std::string("list_on_open=") + (l ? "1" : "0") + "\n";
	// Not before boot: the ini value isn't known yet
	if (state() == status::ready || m_want_nfx.load(std::memory_order_acquire) >= 0)
		text += "native_fx=" + std::to_string(native_fx()) + "\n";
	if (state() == status::ready || m_want_native.load(std::memory_order_relaxed) >= 0)
		text += "native_engine=" + std::to_string(native_engine_wanted() ? 1 : 0) + "\n";
	// 起動の前（戻す予定の状態を返すとき）は、戻す予定のボードをそのまま
	text += state() == status::ready && m_mu ? board_lines() : m_boards_to_apply;
	const uint32_t len = uint32_t(text.size());
	blob.insert(blob.end(), text.begin(), text.end());
	for (int i = 0; i < 4; i++) blob.push_back(uint8_t(len >> (8 * i)));
	blob.insert(blob.end(), SETTINGS_MARK, SETTINGS_MARK + 8);
	return blob;
}

// 後ろに付いた設定を取り外す。音の出口と口 E はここで決め、ボードの行は返す（挿すのは restore）
std::string engine::take_settings(const uint8_t *&p, size_t &n)
{
	if (!p || n < 12 || std::memcmp(p + n - 8, SETTINGS_MARK, 8) != 0)
		return std::string();
	uint32_t len = 0;
	for (int i = 0; i < 4; i++) len |= uint32_t(p[n - 12 + i]) << (8 * i);
	if (len > n - 12)
		return std::string();
	const std::string text(reinterpret_cast<const char *>(p + n - 12 - len), len);
	n -= 12 + len;
	if (!n)
		p = nullptr;
	std::string boards;
	for (size_t at = 0; at < text.size();) {
		size_t end = text.find('\n', at);
		if (end == std::string::npos)
			end = text.size();
		const std::string line = text.substr(at, end - at);
		at = end + 1;
		if (line == "analog=1" || line == "analog=0")
			set_analog(line.back() == '1');
		else if (line == "a_to_e=1" || line == "a_to_e=0")
			set_a_to_e(line.back() == '1');
		else if (line == "list_on_open=1" || line == "list_on_open=0")
			set_list_on_open(line.back() == '1');
		else if (line == "native_fx=0" || line == "native_fx=1" || line == "native_fx=2")
			request_native_fx(line.back() - '0');
		else if (line == "native_engine=0" || line == "native_engine=1")
			request_native_engine(line.back() - '0');
		else if (!line.empty())
			boards += line + "\n";
	}
	// ボードの行が 1 つも無くても「ボード無し」として外させる（空のままだと前のボードが残る）
	return boards.empty() ? std::string("none\n") : boards;
}

// plugin.ini の list_on_open=1（issue #293）。窓を開くときに 1 度読むだけなので、boot の読み方とは別に持つ
bool engine::list_on_open_default()
{
	const std::string ini_dir = smu2000::config_dir();
	if (ini_dir.empty())
		return false;
	bool on = false;
	if (std::FILE *f = std::fopen(smu2000::join(ini_dir, "plugin.ini").c_str(), "rb")) {
		char line[256];
		while (std::fgets(line, sizeof(line), f))
			if (!std::strncmp(line, "list_on_open=", 13))
				on = line[13] == '1';
		std::fclose(f);
	}
	return on;
}

std::vector<uint8_t> engine::save_xg_setup()
{
	std::lock_guard<std::mutex> lock(m_machine);
	if (state() != status::ready || !m_mu)
		return m_deferred_setup;
	apply_deferred_state();
	// 写しは大きい（パート 64 × 256 バイト）ので、この糸の積みには置かない
	std::unique_ptr<ui::xg_snapshot> ram(new ui::xg_snapshot);
	ui::driver::copy_xg(*m_mu, *ram);
	return ui::setup_messages(*ram);
}

bool engine::load_state(const uint8_t *p, size_t n, const uint8_t *setup, size_t setup_n)
{
	if ((!p || !n) && (!setup || !setup_n))
		return false;
	// 後ろに付いたプラグインの設定を先に取り外す（with_settings）。load_state=0 でも出口の設定は戻す
	const std::string boards = take_settings(p, n);
	if ((!p || !n) && (!setup || !setup_n))
		return false;
	// **plugin.ini の load_state=0** なら、ホストが戻してきた状態を使わない（issue #51）。
	// 受け取ったことにして捨てる（断るとホストによっては何度も戻そうとする）
	if (!load_state_allowed()) {
		if (!m_load_state_noted) {
			m_load_state_noted = true;
			log_line("plugin.ini: load_state=0（ホストが戻した状態を使わず、まっさらから始める）");
		}
		return true;
	}
	// 戻す状態があるなら、それが A/D パートの値も持っている。挿したときの初期設定は入れない
	m_ad_through.store(false, std::memory_order_release);
	std::lock_guard<std::mutex> lock(m_machine);
	if (state() == status::failed)
		return false;
	const std::vector<uint8_t> fallback = setup && setup_n ? std::vector<uint8_t>(setup, setup + setup_n)
	                                                       : std::vector<uint8_t>();
	m_boards_to_apply = boards;
	if (state() != status::ready || !m_mu) {
		m_deferred_state.assign(p, p + (p ? n : 0));
		m_deferred_setup = fallback;
		m_deferred = true;
		return true;
	}
	m_deferred = false;
	m_deferred_state.clear();
	m_deferred_setup.clear();
	return restore(p, n, fallback);
}


// ---- 画面で値を触ったことを、プラグインの口へ知らせる

void engine::set_edit_handlers(edit_fn edit, idle_fn idle, raw_fn raw)
{
	std::lock_guard<std::mutex> lock(m_hook_mutex);
	m_on_edit = std::move(edit);
	m_on_idle = std::move(idle);
	m_on_raw = std::move(raw);
}

void engine::notify_edit_raw(u32 addr, int size, int value)
{
	std::lock_guard<std::mutex> lock(m_hook_mutex);
	if (m_on_raw)
		m_on_raw(addr, size, value);
}

void engine::notify_edit(const xg::param &p, int part, int value)
{
	std::lock_guard<std::mutex> lock(m_hook_mutex);
	if (m_on_edit)
		m_on_edit(p, part, value);
}

void engine::notify_idle(bool closing)
{
	std::lock_guard<std::mutex> lock(m_hook_mutex);
	if (m_on_idle)
		m_on_idle(closing);
}


// ---- 機械に触る仕事（SmartMedia の差し替えなど）

bool engine::on_machine(const std::function<void(mu2000 &)> &fn)
{
	std::lock_guard<std::mutex> lock(m_machine);
	if (state() != status::ready || !m_mu)
		return false;
	fn(*m_mu);
	return true;
}

std::string engine::card_path() const
{
	std::lock_guard<std::mutex> lock(m_card_mutex);
	return m_card_path;
}

void engine::set_realtime_workgroup(void *wg)
{
	// The observer arrives on the render thread, so never wait here: just
	// stash it. fill() forwards it while already holding the lock. Wants
	// that arrive before boot survive too, so no boot-time race.
	m_wg_want.store(wg, std::memory_order_release);
}

void engine::card_flush()
{
	const std::string path = card_path();
	if (path.empty() || !m_mu)
		return;
	std::vector<smartmedia::block> blocks;
	const std::function<void(mu2000 &)> take = [&](mu2000 &m) { m.card().take_dirty_blocks(blocks); };
	if (state() == status::ready)
		on_machine(take);
	else
		take(*m_mu);
	std::string err;
	if (!smartmedia::write_blocks(path, blocks, err))
		log_line(err.c_str());
}

void engine::card_eject()
{
	card_flush();
	on_machine([](mu2000 &m) { m.card().eject(); });
	std::lock_guard<std::mutex> lock(m_card_mutex);
	m_card_path.clear();
}

bool engine::card_insert(const std::string &path, std::string &err)
{
	auto card = std::make_shared<smartmedia>();
	if (!card->load(path, err))
		return false;
	if (state() != status::ready) {
		err = "まだ起動していない";
		return false;
	}
	card_flush();
	if (!on_machine([card](mu2000 &m) { m.card() = std::move(*card); m.card_swapped(); })) {
		err = "カードを差せなかった（音声スレッドが応じない）";
		return false;
	}
	std::lock_guard<std::mutex> lock(m_card_mutex);
	m_card_path = path;
	return true;
}

} // namespace vst3
} // namespace smu2000
