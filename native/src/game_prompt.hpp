// Vicord native game prompt (AC26 handsfree button in the title's own prompt manager).
//
// The title's call toast already shows its B/Esc "Cut call" button through the game's prompt
// manager. Instead of drawing any custom UI, Vicord adds a second native prompt button in that
// same manager: control action INPUT_FRONTEND_Y (controller Y / keyboard Tab) with the plain
// label "Handsfree". Prompt creation uses the title's prompt natives; the label is written with
// the title's byte-verified prompt lookup + plain-string setter under the title UI lock.

#ifndef VICORD_GAME_PROMPT_HPP
#define VICORD_GAME_PROMPT_HPP

#include "pengvin_mod.h"

#include <cstdint>

// Call once during pengvin_mod_entry.
bool game_prompt_init(const pengvin_host_api_t* host);

// Title script thread, once per mod tick. wanted=true ensures the native Handsfree prompt is
// registered/valid; wanted=false removes it. No-op when the title symbols/natives are missing
// (reports one warning and stays off) or off the title script thread.
void game_prompt_tick(bool wanted);

// Best-effort removal of the prompt (shutdown thread; guarded).
void game_prompt_shutdown();

// Test / diagnostic helpers.
bool game_prompt_visible();
uint32_t game_prompt_handle_for_tests();
void game_prompt_reset_for_tests();

#endif
