// license:BSD-3-Clause
// The compiled-in LCD glyph table (src/lcdfont_table.h) must match art/lcdfont.txt.
// Needs no ROM. Usage: lcdfont_table_test [path/to/art/lcdfont.txt]
#include "lcdfont.h"
#include "lcdfont_table.h"

#include <cstdio>
#include <map>

int main(int argc, char **argv)
{
	const std::string path = argc > 1 ? argv[1] : "art/lcdfont.txt";
	std::string text;
	if (!smu2000::lcdfont::read_file(path, text)) {
		std::fprintf(stderr, "cannot read %s\n", path.c_str());
		return 2;
	}
	std::vector<smu2000::lcdfont::glyph> gs;
	smu2000::lcdfont::parse(text, gs);
	// later entries win, as in overlay()
	std::map<int, const smu2000::lcdfont::glyph *> want;
	for (const auto &g : gs)
		want[g.code] = &g;

	int bad = 0;
	std::map<int, const smu2000::lcdfont::builtin_glyph *> have;
	for (const auto &g : smu2000::lcdfont::BUILTIN_GLYPHS)
		have[g.code] = &g;
	if (want.size() != have.size()) {
		std::fprintf(stderr, "glyph count: text file %zu, table %zu\n", want.size(), have.size());
		bad++;
	}
	for (const auto &kv : want) {
		auto it = have.find(kv.first);
		if (it == have.end()) {
			std::fprintf(stderr, "0x%02x missing from the table\n", kv.first);
			bad++;
			continue;
		}
		for (int y = 0; y < 8; y++)
			if (it->second->row[y] != kv.second->row[y]) {
				std::fprintf(stderr, "0x%02x row %d differs\n", kv.first, y);
				bad++;
				break;
			}
	}
	for (const auto &kv : have)
		if (!want.count(kv.first)) {
			std::fprintf(stderr, "0x%02x in the table but not in the text file\n", kv.first);
			bad++;
		}
	if (bad) {
		std::fprintf(stderr, "FAIL: run python tools/gen_lcdfont_table.py\n");
		return 1;
	}
	std::printf("lcdfont table: %zu glyphs match\n", want.size());
	return 0;
}
