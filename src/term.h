#pragma once
#include <stddef.h>
#include <stdint.h>

enum { GFX_NONE, GFX_DIRECT, GFX_SHM };

struct term {
    int cols, rows, cell_w, cell_h;
    int gfx;                    /* how pixels get to the terminal */
    int kbd;                    /* kitty keyboard: keys come with press, repeat and release */
    int mouse_px;               /* the mouse is reported in pixels, not cells */
    uint8_t *canvas;            /* without graphics: RGB, shown as ▀ half blocks */
    int cw, ch;
    size_t canvas_cap;
    char *out;                  /* everything for one frame, written at once */
    size_t out_len, out_cap;
    uint8_t *pack;              /* a rectangle's rows, back to back */
    size_t pack_cap;
    unsigned shm_n;
    struct { uint8_t *m; size_t n; int w, h; char name[64]; } mem;     /* term_image_mem's, till it's sent */
};

int term_open(struct term *t);
void term_close(struct term *t);
void term_size(struct term *t);
void term_printf(struct term *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void term_flush(struct term *t);

/* No graphics: a w x h RGB canvas, shown as ▀ half blocks (2 rows a cell) at the top left. */
uint8_t *term_canvas(struct term *t, int w, int h);
void term_present_cells(struct term *t);

/* kitty graphics. The terminal keeps images, so a frame only sends what changed.
 * term_image sends a w x h rectangle (rows `stride` bytes apart) as image `id`, or with
 * edit, writes it into image `id` at x,y. */
void term_image(struct term *t, unsigned id, const uint8_t *rgb, size_t stride, int w, int h, int edit, int x, int y);
/* A big picture can be drawn right where the terminal reads it, so it's copied once: w x h RGB,
 * then term_image_send(id). NULL: no shared memory, draw it elsewhere and use term_image. */
uint8_t *term_image_mem(struct term *t, int w, int h);
void term_image_send(struct term *t, unsigned id);
/* One that can be see-through. */
void term_image_rgba(struct term *t, unsigned id, const uint8_t *rgba, int w, int h);
/* Show the part sx,sy,sw,sh of image id at cell col,row (from 1) plus X,Y pixels. */
void term_place(struct term *t, unsigned id, unsigned pid, int col, int row, int X, int Y, int sx, int sy, int sw,
                int sh, int z);
/* The same, stretched over cols x rows cells: the terminal does the scaling. */
void term_stretch(struct term *t, unsigned id, unsigned pid, int col, int row, int cols, int rows, int sx, int sy,
                  int sw, int sh, int z);
void term_unplace(struct term *t, unsigned id, unsigned pid);
void term_forget(struct term *t, unsigned id);
