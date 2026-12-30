// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the progress screen of the startup shader precompile ("The Bell Road"). After an install
// or a driver update the driver compiles every pipeline library before the game's first frame:
// 26 minutes of black window on an Intel Arc B390 after a Mesa update. The screen shows the
// count, the share done and the time left over the art meanwhile. BB_STARTUP_SCREEN=0: the black
// window as before.
#pragma once

#include <functional>

struct ImFontAtlas;

namespace BbStartupScreen {

/// BB_STARTUP_SCREEN (default on).
bool Enabled();

/// Presenter, on the thread that builds it: runs `work` (the startup precompile). When it takes
/// longer than a moment, a thread shows the screen meanwhile through `present` (one frame; the
/// overlay draws the screen into it). Without the screen: `work` alone.
void Run(const std::function<void()>& work, const std::function<void()>& present);

/// BbOverlay::Init, under the overlay's lock: the screen's two typefaces.
void AddFonts(ImFontAtlas* atlas);
/// The screen is up: the overlay draws it and nothing else (present thread).
bool Visible();
/// Inside the overlay's ImGui frame: the whole screen, `width` x `height` pixels.
void Draw(float width, float height);

} // namespace BbStartupScreen
