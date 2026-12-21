/*
 * Run on the host after configuring Sphaira. From build/Release/_deps:
 * cc -std=c99 -Inanovg-src/source -Inanovg-src/include -Inanovg-src/include/nanovg \
 *    -Istb_nanovg-src ../../../tools/tests/test_nanovg_oom.c -lm -o test_nanovg_oom
 * ./test_nanovg_oom
 */
#include <assert.h>
#include <stdlib.h>

static int fail_resize;

static void* test_realloc(void* ptr, size_t size) {
    return fail_resize ? NULL : realloc(ptr, size);
}

#define realloc test_realloc
#define NVG_NO_STB
#include "nanovg.c"
#undef realloc

static int fail_create, fail_upload, created, deleted, uploads;

static int init(void* user) { return 1; }
static void flush(void* user) {}

static int create_texture(void* user, int type, int w, int h, int flags, const unsigned char* data) {
    return fail_create ? 0 : ++created;
}

static int texture_size(void* user, int image, int* w, int* h) {
    assert(image > 0);
    *w = image == 1 ? NVG_INIT_FONTIMAGE_SIZE : 2 * NVG_INIT_FONTIMAGE_SIZE;
    *h = NVG_INIT_FONTIMAGE_SIZE;
    return 1;
}

static int delete_texture(void* user, int image) {
    assert(image > 0);
    ++deleted;
    return 1;
}

static int upload_texture(void* user, int image, int x, int y, int w, int h, const unsigned char* data) {
    assert(image == 1 && x == 0 && y == 0 && w == 2 && h == 2);
    ++uploads;
    return !fail_upload;
}

int main(void) {
    NVGparams params = {
        .renderCreate = init, .renderFlush = flush,
        .renderCreateTexture = create_texture, .renderGetTextureSize = texture_size,
        .renderDeleteTexture = delete_texture, .renderUpdateTexture = upload_texture,
    };
    NVGcontext* ctx = nvgCreateInternal(&params);
    assert(ctx && ctx->fontImages[0] == 1);
    unsigned char* pixels = ctx->fs->texData;

    // FontStash starts with a dirty 2x2 white rectangle. A failed upload
    // must block atlas replacement and leave the same rectangle pending.
    fail_upload = 1;
    assert(!nvg__allocTextAtlas(ctx));
    assert(uploads == 1 && created == 1);
    fail_upload = 0;
    nvg__flushTextTexture(ctx);
    nvg__flushTextTexture(ctx);
    assert(uploads == 2);

    fail_create = 1;
    assert(!nvg__allocTextAtlas(ctx));
    nvgEndFrame(ctx);
    assert(ctx->fontImageIdx == 0 && ctx->fontImages[0] == 1);
    assert(ctx->fs->texData == pixels && deleted == 0);

    fail_create = 0;
    fail_resize = 1;
    assert(!nvg__allocTextAtlas(ctx));
    assert(ctx->fontImageIdx == 0 && ctx->fontImages[1] == 0);
    assert(ctx->fs->texData == pixels && ctx->fs->atlas->width == NVG_INIT_FONTIMAGE_SIZE);
    assert(created == 2 && deleted == 1);

    fail_resize = 0;
    assert(nvg__allocTextAtlas(ctx));
    nvgEndFrame(ctx);
    assert(ctx->fontImageIdx == 0 && ctx->fontImages[0] == 3);
    nvgDeleteInternal(ctx);
    assert(created == deleted);
    return 0;
}
