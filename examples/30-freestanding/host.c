/* The "machine": owns the framebuffer and the Console struct, calls into the
 * freestanding vLang module, then dumps the screen as text. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint16_t *cells;
    int32_t width, height, col, row;
    uint16_t attr;
} Console;   /* must match `struct Console` in console.vl */

void console_init(Console *c, uint16_t *cells, int32_t w, int32_t h);
void console_set_color(Console *c, uint8_t fg, uint8_t bg);
void console_write(Console *c, const char *text, int32_t len);
void console_write_int(Console *c, int64_t v);
int32_t console_layout_check(void);

static void say(Console *c, const char *s) { console_write(c, s, (int32_t)strlen(s)); }

int main(void) {
    enum { W = 40, H = 12 };
    static uint16_t fb[W * H];
    Console con;
    if (console_layout_check() != (int32_t)sizeof(Console)) {
        printf("layout mismatch: vLang %d, C %zu\n", console_layout_check(), sizeof(Console));
        return 1;
    }
    console_init(&con, fb, W, H);
    say(&con, "vOS console (freestanding vLang)\n");
    console_set_color(&con, 14, 1);
    say(&con, "yellow on blue\n");
    console_set_color(&con, 7, 0);
    for (int i = 1; i <= 8; i++) {
        say(&con, "line ");
        console_write_int(&con, i * i * -1000);
        say(&con, "\tok\n");
    }
    say(&con, "this long line wraps at forty columns, then scrolls");

    int coloured = 0;
    printf("+");
    for (int x = 0; x < W; x++) printf("-");
    printf("+\n");
    for (int y = 0; y < H; y++) {
        printf("|");
        for (int x = 0; x < W; x++) {
            uint16_t cell = fb[y * W + x];
            if ((cell >> 8) != 0x07) coloured++;
            putchar(cell & 0xFF);
        }
        printf("|\n");
    }
    printf("+");
    for (int x = 0; x < W; x++) printf("-");
    printf("+\ncursor at row %d, column %d; %d cells not in the default colour\n", con.row, con.col, coloured);
    return 0;
}
