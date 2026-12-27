// The menu's Multiplayer page (runtime/ui/coop_menu.mm), TOTK 1.4.3 only: BOTWRecompAndroid's page (its
// runtime/ui/coop_menu.mm), trimmed to what co-op P1 has - nickname, rooms found on the Wi-Fi, join by address / link /
// invite code, create a room, the internet invite, and the room's players once one runs. No voice, no PC mode and no
// host's world yet. Hooks (menu.mm): the tab id 11 in tabs_body / settings_page; coop_menu_leave() when the menu closes.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "imgui.h"

// This game version has co-op (1.4.3): the tab is shown only then
bool coop_menu_available(void);
// The page, into the current window (like mods_tab_draw). in_game false: the start screen's Settings - only the options
// (enable, nickname): a room is created or joined from the in-game menu.
void coop_menu_draw(float scale, bool in_game);
// The menu closed (or left the page for good): stops listening for rooms on the Wi-Fi
void coop_menu_leave(void);

// "totkcoop://<ip>[:<port>][/<code>]", or the same without the scheme, or just "<ip>[:<port>]": the parts (the code
// percent-decoded; "" none; port 0: not given). false: not an address.
bool coop_link_parse(const char *text, char *addr, size_t addr_cap, int *port, char *code, size_t code_cap);
// The link for that room (code may be ""): out "totkcoop://192.168.1.4:47100/<code>"
void coop_link_make(const char *addr, int port, const char *code, char *out, size_t cap);
