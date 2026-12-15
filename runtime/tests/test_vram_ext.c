/* vram_ext_texture_rect: texture rects under a 682-wide framebuffer (rows 0..479) versus framebuffer rects. */
#include "vram_ext.h"
#include <stdio.h>
#include <stdlib.h>

static int failures;

static void expect(const char *what, int got, int want) {
    if (got == want) return;
    printf("FAIL %s: got %d, want %d\n", what, got, want);
    failures++;
}

int main(void) {
#ifdef _WIN32
    _putenv("PSX_VRAM_EXTENSION=1");
#else
    setenv("PSX_VRAM_EXTENSION", "1", 1);
#endif
    vram_ext_set_backend(VRAM_EXT_BACKEND_OPENGL);
    expect("no wide frame yet", vram_ext_texture_rect(576, 336, 16, 16), 0);
    vram_ext_set_region(1, 0, 0, 681, 479);
    vram_ext_set_region(0, 0, 0, 0, 0);   /* the gate closes, the geometry stays */
    expect("kit plate", vram_ext_texture_rect(576, 336, 16, 16), 1);
    expect("page across the right edge", vram_ext_texture_rect(640, 0, 64, 256), 1);
    expect("framebuffer strip", vram_ext_texture_rect(0, 240, 682, 240), 0);
    expect("rect from the guest columns", vram_ext_texture_rect(500, 0, 32, 16), 0);
    expect("right of the frame", vram_ext_texture_rect(682, 0, 64, 64), 0);
    expect("CLUT rows below the frame", vram_ext_texture_rect(576, 480, 16, 1), 0);
    vram_ext_set_backend(VRAM_EXT_BACKEND_SOFTWARE);
    expect("software backend", vram_ext_texture_rect(576, 336, 16, 16), 0);
    if (!failures) printf("vram_ext_test: OK\n");
    return failures != 0;
}
