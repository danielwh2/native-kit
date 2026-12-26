#include "dormer.h"
#include <cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <pango/pangocairo.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Draw in view coordinates on the returned image. The live document never changes.
static void Mark(cairo_t *cr, JVal *nodes, double scale) {
    double width = 0, height = 0;
    cairo_surface_t *surface = cairo_get_target(cr);
    width = cairo_image_surface_get_width(surface);
    height = cairo_image_surface_get_height(surface);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans Bold 12");
    pango_layout_set_font_description(layout, font);
    for (int i = 0; i < nodes->count; i++) {
        JVal *node = nodes->items[i];
        JVal *box = jget(node, "box");
        if (!box) continue;
        double x = jgetn(box, "x", 0) * scale;
        double y = jgetn(box, "y", 0) * scale;
        double w = jgetn(box, "width", 0) * scale;
        double h = jgetn(box, "height", 0) * scale;
        if (x + w < 0 || y + h < 0 || x > width || y > height) continue;
        cairo_save(cr);
        cairo_set_source_rgba(cr, 1, 0, 0, 1);
        cairo_set_line_width(cr, 1);
        cairo_rectangle(cr, x + 0.5, y + 0.5, w, h);
        cairo_stroke(cr);

        JVal *mark = jget(node, "mark");
        char label[32];
        if (mark && mark->kind == J_NUM) g_snprintf(label, sizeof label, "%.0f", mark->num);
        else g_snprintf(label, sizeof label, "%d", i + 1);
        pango_layout_set_text(layout, label, -1);
        int text_w = 0, text_h = 0;
        pango_layout_get_pixel_size(layout, &text_w, &text_h);
        double lw = text_w + 8, lh = 18;
        double lx = x < 0 ? 0 : x, ly = y - lh;
        if (lx + lw > width) lx = width - lw;
        if (lx < 0) lx = 0;
        if (ly < 0) ly = 0;
        if (ly + lh > height) ly = height - lh;
        cairo_rectangle(cr, lx, ly, lw, lh);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, 1);
        cairo_move_to(cr, lx + 4, ly + 1);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
    }
    pango_font_description_free(font);
    g_object_unref(layout);
}

typedef struct { GByteArray *bytes; } Sink;

static cairo_status_t WriteChunk(void *closure, const unsigned char *data, unsigned int length) {
    Sink *sink = closure;
    g_byte_array_append(sink->bytes, data, length);
    return CAIRO_STATUS_SUCCESS;
}

static const size_t inlineLimit = 24 * 1024 * 1024;

JVal *SnapshotDeliver(cairo_surface_t *surface, const char *path, const char *caption, JVal *marks, double scale) {
    if (!surface) return Failure("Missing image");
    int type = cairo_surface_get_type(surface);
    if (type != CAIRO_SURFACE_TYPE_IMAGE) {
        // WebKit snapshots are image surfaces; convert anything else so marks can draw.
        int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
        if (w <= 0 || h <= 0) return Failure("Missing image");
        cairo_surface_t *copy = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        cairo_t *cr = cairo_create(copy);
        cairo_set_source_surface(cr, surface, 0, 0);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_destroy(surface);
        surface = copy;
    }
    if (marks && marks->kind == J_ARR && marks->count) {
        cairo_surface_flush(surface);
        cairo_t *cr = cairo_create(surface);
        Mark(cr, marks, scale > 0 ? scale : 1.0);
        cairo_destroy(cr);
        cairo_surface_mark_dirty(surface);
    }
    int width = cairo_image_surface_get_width(surface);
    int height = cairo_image_surface_get_height(surface);
    Sink sink = { g_byte_array_new() };
    cairo_status_t status = cairo_surface_write_to_png_stream(surface, WriteChunk, &sink);
    cairo_surface_destroy(surface);
    if (status != CAIRO_STATUS_SUCCESS) {
        g_byte_array_free(sink.bytes, TRUE);
        return Failure("PNG encoding failed");
    }
    return DeliverPNG(sink.bytes, width, height, path, caption);
}

// Only clean up a path this call created. Never overwrite existing user files.
JVal *WriteNew(const char *path, const void *data, size_t length) {
    if (!g_path_is_absolute(path)) return Failure("Expected an absolute output path");
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) return Failure("Output path already exists or cannot be written");
    size_t written = 0;
    while (written < length) {
        ssize_t n = write(fd, (const uint8_t *)data + written, length - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        written += (size_t)n;
    }
    if (close(fd) || written != length) {
        unlink(path);
        return Failure("Cannot write output");
    }
    return NULL;
}

JVal *DeliverPNG(GByteArray *bytes, int width, int height, const char *path, const char *caption) {
    JVal *result = jobj();
    jsetstr(result, "text", caption ? caption : "Viewport");
    if (path) {
        JVal *failure = WriteNew(path, bytes->data, bytes->len);
        g_byte_array_free(bytes, TRUE);
        if (failure) { jfree(result); return failure; }
        jsetstr(result, "screenshotPath", path);
        jsetnum(result, "width", width);
        jsetnum(result, "height", height);
        return result;
    }
    if (bytes->len > inlineLimit) {
        g_byte_array_free(bytes, TRUE);
        jfree(result);
        return Failure("PNG exceeds inline limit, supply output");
    }
    char *base64 = g_base64_encode(bytes->data, bytes->len);
    g_byte_array_free(bytes, TRUE);
    JVal *shot = jobj();
    jsetstr(shot, "data", base64);
    g_free(base64);
    jsetstr(shot, "mimeType", "image/png");
    jsetnum(shot, "width", width);
    jsetnum(shot, "height", height);
    jset(result, "screenshot", shot);
    return result;
}
