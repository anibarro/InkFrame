#pragma once
#include <stdbool.h>
#include <stdint.h>

#define UI_BACK (-1)
#define UI_TIMEOUT (-2)
#define UI_FAILED (-3)
#define UI_FOOTER (-4) /* the danger button at the bottom was picked */

/* The 200x200 layout every screen shares: a 28 px title bar, a 140 px list of 35 px rows (about 4 at a
 * time, big enough for a fingertip), and a 32 px button bar at the bottom. All text is 2x, except the
 * section labels, which are 1x. */
#define UI_HEAD_H 28
#define UI_FOOT_Y 168

typedef enum { UI_HEADER, UI_ITEM, UI_TOGGLE, UI_LINK } ui_kind_t;
typedef enum { UI_ICON_NONE, UI_ICON_FRAME, UI_ICON_PHOTOS, UI_ICON_VIDEO, UI_ICON_SETTINGS, UI_ICON_POWER, UI_ICON_RECEIVE } ui_icon_t;
typedef enum { UI_FOOTER_BACK, UI_FOOTER_DANGER } ui_footer_t;

typedef struct {
    ui_kind_t kind;
    const char *label;  /* HEADER: the section name */
    const char *value;  /* ITEM: shown in a box on the right; tapping it changes it */
    bool on;            /* TOGGLE: the switch position */
    ui_icon_t icon;
} ui_entry_t;

#define UI_SECTION(text) {.kind = UI_HEADER, .label = (text)}
#define UI_ROW(text, shown) {.kind = UI_ITEM, .label = (text), .value = (shown)}
#define UI_SWITCH(text, state) {.kind = UI_TOGGLE, .label = (text), .on = (state)}
#define UI_GO(text, symbol) {.kind = UI_LINK, .label = (text), .icon = (symbol)}

/* A list the buttons and touch both drive. BOOT moves down (hold: up), PWR picks, both buttons, a long
 * touch or a swipe right go back; tap a row to pick it, swipe up or down for the next or previous page.
 * `selected` indexes the entries, or equals count for the bottom button. Returns the entry, UI_BACK (also
 * for the back button), UI_FOOTER for the danger button, UI_TIMEOUT after idle_ms without input (negative:
 * never), or UI_FAILED if the panel failed. */
int ui_list(const char *title, const ui_entry_t *entries, unsigned count, unsigned *selected,
            ui_footer_t footer, const char *footer_label, int32_t idle_ms);

/* The same for a plain list of names (photos, videos), with a back button. Returns the item. */
int ui_menu(const char *title, const char *const *items, unsigned count, unsigned *selected, int32_t idle_ms);

/* Shows the battery level and the time at the right end of the title bar, until turned off. Reads the
 * battery and the clock when turned on. */
void ui_show_status(bool on);

/* The status bar over the top STATUS_BAR_H rows of a 1 bpp panel-size frame (the photo frame's): black, with
 * the time at the left and the battery at the right, in white. Reads the clock and the battery. */
#define UI_STATUS_BAR_H 11
void ui_draw_status_bar(uint8_t *frame);

/* Pieces of the layout, for screens that draw their own content: the title bar and the bottom button. */
void ui_draw_header(uint8_t *frame, const char *title);
/* A button: black with white text when solid, else a frame with black text. */
void ui_draw_button(uint8_t *frame, int x, int y, int w, int h, const char *label, bool solid);
void ui_draw_footer(uint8_t *frame, ui_footer_t style, const char *label, bool selected);

/* A message until any input or timeout_ms. False if the panel failed. */
bool ui_notice(const char *title, const char *line1, const char *line2, int32_t timeout_ms);

/* Waits for input while keeping the panel serviced. False on timeout. */
#include "input.h"
bool ui_wait(input_event_t *event, int64_t until);
