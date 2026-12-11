#include "draw.h"
#include <stdio.h>
#include <string.h>

/* Five columns per glyph, low bit at the top. Upper case, digits and common punctuation. */
static const uint8_t letters[26][5] = {
    {126,9,9,9,126}, {127,73,73,73,54}, {62,65,65,65,34}, {127,65,65,34,28}, {127,73,73,73,65},
    {127,9,9,9,1}, {62,65,73,73,122}, {127,8,8,8,127}, {0,65,127,65,0}, {32,64,65,63,1},
    {127,8,20,34,65}, {127,64,64,64,64}, {127,2,12,2,127}, {127,4,8,16,127}, {62,65,65,65,62},
    {127,9,9,9,6}, {62,65,81,33,94}, {127,9,25,41,70}, {38,73,73,73,50}, {1,1,127,1,1},
    {63,64,64,64,63}, {31,32,64,32,31}, {63,64,56,64,63}, {99,20,8,20,99}, {3,4,120,4,3},
    {97,81,73,69,67},
};
static const uint8_t digits[10][5] = {
    {62,81,73,69,62}, {0,66,127,64,0}, {98,81,73,73,70}, {34,65,73,73,54}, {24,20,18,127,16},
    {39,69,69,69,57}, {62,73,73,73,50}, {1,113,9,5,3}, {54,73,73,73,54}, {6,73,73,73,62},
};

static const uint8_t *glyph(char c)
{
    static const struct { char c; uint8_t g[5]; } punctuation[] = {
        {'-', {8,8,8,8,8}}, {':', {0,0,20,0,0}}, {'/', {64,32,8,2,1}}, {'.', {0,0,64,0,0}},
        {',', {0,128,64,0,0}}, {'>', {65,34,20,8,0}}, {'<', {0,8,20,34,65}}, {'_', {64,64,64,64,64}},
        {'*', {20,8,62,8,20}}, {'=', {20,20,20,20,20}}, {'(', {0,28,34,65,0}}, {')', {0,65,34,28,0}},
        {'!', {0,0,95,0,0}}, {'?', {2,1,81,9,6}}, {'\'', {0,0,3,0,0}}, {'+', {8,8,62,8,8}},
        {'&', {54,73,85,34,80}}, {'#', {20,127,20,127,20}}, {'%', {35,19,8,100,98}}, {'[', {0,127,65,65,0}},
        {']', {0,65,65,127,0}}, {'|', {0,0,127,0,0}}, {'~', {8,4,8,16,8}}, {'@', {62,65,93,85,30}},
    };
    static const uint8_t blank[5] = {0};
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= '0' && c <= '9') return digits[c - '0'];
    for (size_t i = 0; i < sizeof(punctuation) / sizeof(punctuation[0]); ++i)
        if (punctuation[i].c == c) return punctuation[i].g;
    return blank;
}

void draw_pixel(uint8_t *frame, int x, int y, bool black)
{
    if (x < 0 || y < 0 || x >= DRAW_SIZE || y >= DRAW_SIZE) return;
    uint8_t *byte = &frame[y * DRAW_ROW_BYTES + x / 8];
    const uint8_t bit = (uint8_t)(0x80u >> (x % 8));
    if (black) *byte &= (uint8_t)~bit; else *byte |= bit;
}

void draw_fill(uint8_t *frame, bool black) { memset(frame, black ? 0x00 : 0xff, DRAW_ROW_BYTES * DRAW_SIZE); }

void draw_rect(uint8_t *frame, int x, int y, int w, int h, bool black)
{
    for (int yy = y; yy < y + h; ++yy) for (int xx = x; xx < x + w; ++xx) draw_pixel(frame, xx, yy, black);
}

void draw_text(uint8_t *frame, int x, int y, const char *text, unsigned scale, bool black)
{
    for (; *text; ++text, x += 6 * (int)scale) {
        const uint8_t *g = glyph(*text);
        for (int col = 0; col < 5; ++col) for (int row = 0; row < 8; ++row)
            if (g[col] & (1u << row))
                for (unsigned dy = 0; dy < scale; ++dy) for (unsigned dx = 0; dx < scale; ++dx)
                    draw_pixel(frame, x + col * (int)scale + (int)dx, y + row * (int)scale + (int)dy, black);
    }
}

int draw_text_width(const char *text, unsigned scale)
{
    const size_t n = strlen(text);
    return n ? (int)((n * 6 - 1) * scale) : 0;
}

void draw_text_centered(uint8_t *frame, int y, const char *text, unsigned scale, bool black)
{
    draw_text(frame, (DRAW_SIZE - draw_text_width(text, scale)) / 2, y, text, scale, black);
}

void draw_fit(char *out, size_t size, const char *text, unsigned max_chars)
{
    if (!size) return;
    const size_t n = strlen(text);
    if (n <= max_chars || max_chars < 3) { snprintf(out, size, "%.*s", (int)max_chars, text); return; }
    snprintf(out, size, "%.*s..", (int)(max_chars - 2), text);
}
