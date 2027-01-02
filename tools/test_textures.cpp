// license:BSD-3-Clause
// The panel's pictures must not pile up on the GPU (src/ui/tex.h, src/ui/svg.h).
// Needs no ROM, no window and no GPU: a stand-in backend follows the same rules
// as the real ones (imgui_impl_dx11.cpp and the others) -- create on WantCreate,
// destroy on WantDestroy once the texture has gone unused for a frame, and
// destroy whatever is still listed at shutdown.
#include "ui/svg.h"
#include "ui/tex.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

static int g_live = 0;

static void destroy(ImTextureData *t)
{
	if (t->TexID != ImTextureID_Invalid)
		g_live--;
	t->SetTexID(ImTextureID_Invalid);
	t->BackendUserData = nullptr;
	t->SetStatus(ImTextureStatus_Destroyed);
}

static void backend_render()
{
	for (ImTextureData *t : ImGui::GetPlatformIO().Textures) {
		if (t->Status == ImTextureStatus_WantCreate) {
			g_live++;
			t->SetTexID(1);
			t->BackendUserData = &g_live;
			t->SetStatus(ImTextureStatus_OK);
		} else if (t->Status == ImTextureStatus_WantUpdates) {
			t->SetStatus(ImTextureStatus_OK);
		}
		if (t->Status == ImTextureStatus_WantDestroy && t->UnusedFrames > 0)
			destroy(t);
	}
}

static void backend_shutdown()
{
	for (ImTextureData *t : ImGui::GetPlatformIO().Textures)
		if (t->RefCount == 1)
			destroy(t);
	ImGui::GetIO().BackendFlags &= ~ImGuiBackendFlags_RendererHasTextures;
}

int main()
{
	int bad = 0;
	// The pictures outlive the window, as the panel does (ui/tex.h)
	std::shared_ptr<ui::svg_art> pics[4];
	for (int window = 0; window < 3; window++) {
		ImGuiContext *const ctx = ImGui::CreateContext();
		ImGui::SetCurrentContext(ctx);
		ImGuiIO &io = ImGui::GetIO();
		io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
		io.DisplaySize = ImVec2(500, 500);
		io.IniFilename = nullptr;
		int peak = 0;
		// A new size every frame: panel::layout remakes the four key symbols
		for (int i = 0; i < 40; i++) {
			const int size = 10 + i % 18;
			const std::vector<uint32_t> px(size_t(size) * size_t(size), 0xffffffff);
			for (auto &p : pics) {
				p = std::make_shared<ui::svg_art>();
				p->load_pixels(size, size, px);
			}
			ImGui::NewFrame();
			ui::im::drop_retired_textures();
			for (auto &p : pics)
				p->draw(ImGui::GetBackgroundDrawList(), RECT{ 0, 0, size, size });
			ImGui::Render();
			backend_render();
			peak = std::max(peak, g_live);
		}
		backend_shutdown();                  // the order every *_stop() uses
		ui::im::drop_user_textures();
		ImGui::DestroyContext(ctx);
		std::printf("window %d: at most %d textures, %d left after closing\n", window + 1, peak, g_live);
		// four in use, the four they replaced, and the font
		if (peak > 9 || g_live != 0)
			bad++;
	}
	if (bad)
		std::fprintf(stderr, "panel textures are left behind\n");
	return bad ? 1 : 0;
}
