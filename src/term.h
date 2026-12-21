#pragma once
#include <stddef.h>
#include <stdint.h>

enum { GFX_NONE, GFX_DIRECT, GFX_SHM };

struct term {
    int cols, rows, cell_w, cell_h;
    int gfx;                    /* how pixels get to the terminal */
    uint8_t *canvas;            /* RGB, drawn into directly (with shm, it's the shared memory) */
    int cw, ch;                 /* canvas size in pixels */
    size_t canvas_cap;
    char *out;                  /* everything for one frame, written at once */
    size_t out_len, out_cap;
    unsigned frame;
};

int term_open(struct term *t);
void term_close(struct term *t);
void term_size(struct term *t);
/* A w x h RGB canvas to draw the next frame into. */
uint8_t *term_canvas(struct term *t, int w, int h);
/* The canvas at the top left: pixels if the terminal can, else ▀ half blocks (2 rows a cell). */
void term_present(struct term *t);
/* Get the next canvas ready while nothing's waiting on it. */
void term_prepare(struct term *t);
void term_printf(struct term *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void term_flush(struct term *t);
