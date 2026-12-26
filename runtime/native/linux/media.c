#include "dormer.h"
#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- helpers ----

static char *InputPath(JVal *args) {
    const char *path = jgets(args, "path");
    if (!path || !g_path_is_absolute(path)) return NULL;
    struct stat info;
    if (stat(path, &info) || !S_ISREG(info.st_mode)) return NULL;
    return g_strdup(path);
}

static JVal *DeliverBgra(cairo_surface_t *surface, const char *path, const char *caption) {
    return SnapshotDeliver(surface, path, caption, NULL, 1.0);
}

static JVal *DeliverPixels(uint8_t *bytes, int width, int height, const char *path, const char *caption) {
    // bytes are BGRA (cairo ARGB32 premultiplied, opaque).
    cairo_surface_t *surface = cairo_image_surface_create_for_data(bytes, CAIRO_FORMAT_ARGB32, width, height, width * 4);
    JVal *result = DeliverBgra(surface, path, caption);
    free(bytes);
    return result;
}

static const char *FormatName(const char *name) {
    if (!name) return "unknown";
    if (strcmp(name, "png") == 0) return "public.png";
    if (strcmp(name, "jpeg") == 0 || strcmp(name, "jpg") == 0) return "public.jpeg";
    if (strcmp(name, "gif") == 0) return "com.compuserve.gif";
    if (strcmp(name, "webp") == 0) return "org.webmproject.webp";
    if (strcmp(name, "tiff") == 0) return "public.tiff";
    if (strcmp(name, "bmp") == 0) return "com.microsoft.bmp";
    return name;
}

static JVal *ProbeImage(const char *path) {
    int width = 0, height = 0;
    GdkPixbufFormat *format = gdk_pixbuf_get_file_info(path, &width, &height);
    if (!format) return NULL;
    int frames = 1;
    char *name = gdk_pixbuf_format_get_name(format);
    if (name && strcmp(name, "gif") == 0) {
        GdkPixbufAnimation *animation = gdk_pixbuf_animation_new_from_file(path, NULL);
        if (animation) {
            if (!gdk_pixbuf_animation_is_static_image(animation)) {
                GTimeVal start;
                g_get_current_time(&start);
                GdkPixbufAnimationIter *iter = gdk_pixbuf_animation_get_iter(animation, &start);
                frames = 0;
                while (frames < 10000) {
                    frames++;
                    if (!gdk_pixbuf_animation_iter_advance(iter, NULL)) break;
                    if (gdk_pixbuf_animation_iter_get_delay_time(iter) < 0) break;
                    if (gdk_pixbuf_animation_iter_on_currently_loading_frame(iter)) break;
                }
                g_object_unref(iter);
            }
            g_object_unref(animation);
        }
    }
    JVal *result = jobj();
    jsetstr(result, "type", "image");
    jsetnum(result, "width", width);
    jsetnum(result, "height", height);
    jsetnum(result, "frames", frames);
    jsetstr(result, "format", FormatName(name));
    g_free(name);
    return result;
}

static JVal *Batch(JVal *args) {
    const char *directory = jgets(args, "directory");
    if (!directory || !g_path_is_absolute(directory)) return Failure("Expected absolute directory");
    JVal *paths = jget(args, "paths");
    double maxSize = jgetn(args, "maxSize", 320);
    JVal *outputs = jarr();
    for (int i = 0; paths && i < paths->count; i++) {
        const char *source = paths->items[i]->kind == J_STR ? paths->items[i]->str : NULL;
        GdkPixbuf *pixbuf = source && g_path_is_absolute(source)
            ? gdk_pixbuf_new_from_file_at_size(source, (int)maxSize, (int)maxSize, NULL) : NULL;
        char *dest = g_strdup_printf("%s/%04d.jpg", directory, i);
        char *jpeg = NULL;
        gsize size = 0;
        JVal *failure;
        if (pixbuf && gdk_pixbuf_save_to_buffer(pixbuf, &jpeg, &size, "jpeg", NULL, "quality", "85", NULL))
            failure = WriteNew(dest, jpeg, size);
        else
            failure = Failure("Cannot produce thumbnail");
        g_free(jpeg);
        if (pixbuf) g_object_unref(pixbuf);
        if (failure) {
            g_free(dest);
            for (int j = 0; j < outputs->count; j++) unlink(outputs->items[j]->str);
            jfree(outputs);
            return failure;
        }
        jpush(outputs, jstr(dest));
        g_free(dest);
    }
    JVal *result = jobj();
    jset(result, "paths", outputs);
    return result;
}

// ---- video ----

typedef struct {
    AVFormatContext *format;
    int video_index, audio_index, audio_tracks;
    double duration, fps;
    int64_t origin;
    int width, height;
    int rotation;
    const char *codec;
} Video;

static void VideoClose(Video *video) {
    if (video->format) avformat_close_input(&video->format);
}

static int VideoOpen(const char *path, Video *video, const char **reason) {
    memset(video, 0, sizeof *video);
    video->video_index = video->audio_index = -1;
    if (avformat_open_input(&video->format, path, NULL, NULL) < 0) { *reason = "Cannot open media"; return 0; }
    if (avformat_find_stream_info(video->format, NULL) < 0) { *reason = "Cannot load tracks"; VideoClose(video); return 0; }
    video->video_index = av_find_best_stream(video->format, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (video->video_index < 0) { *reason = "Missing or protected video track"; VideoClose(video); return 0; }
    AVStream *stream = video->format->streams[video->video_index];
    AVCodecParameters *par = stream->codecpar;
    video->audio_tracks = 0;
    for (unsigned i = 0; i < video->format->nb_streams; i++) {
        if (video->format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            video->audio_tracks++;
            if (video->audio_index < 0) video->audio_index = (int)i;
        }
    }
    // Like the AVFoundation asset timeline, run from zero to the end of the longest track.
    // Transport streams have no movie timeline, so their clock starts at the first timestamp.
    AVFormatContext *format = video->format;
    if ((format->iformat->flags & AVFMT_TS_DISCONT) && format->start_time != AV_NOPTS_VALUE)
        video->origin = format->start_time;
    double duration = 0;
    for (unsigned i = 0; i < format->nb_streams; i++) {
        AVStream *track = format->streams[i];
        if (track->duration == AV_NOPTS_VALUE || (track != stream && track->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)) continue;
        int64_t start = track->start_time != AV_NOPTS_VALUE && track->start_time > 0 ? track->start_time : 0;
        duration = fmax(duration, (start + track->duration) * av_q2d(track->time_base) - video->origin / (double)AV_TIME_BASE);
    }
    // Matroska has no track durations. Its file duration already counts from zero.
    if (duration <= 0 && format->duration != AV_NOPTS_VALUE) duration = format->duration / (double)AV_TIME_BASE;
    AVRational rate = stream->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) rate = stream->r_frame_rate;
    video->duration = duration;
    video->fps = rate.num > 0 && rate.den > 0 ? av_q2d(rate) : 0;
    video->width = par->width;
    video->height = par->height;
    video->codec = avcodec_get_name(par->codec_id);

    const AVPacketSideData *matrix = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data,
                                                             AV_PKT_DATA_DISPLAYMATRIX);
    if (matrix && matrix->size >= sizeof(int32_t) * 9) {
        double rotation = av_display_rotation_get((const int32_t *)matrix->data);
        if (isfinite(rotation)) {
            int r = ((int)lround(rotation) % 360 + 360) % 360;
            if (r % 90 == 0) video->rotation = r;
            if (r == 90 || r == 270) {
                int t = video->width;
                video->width = video->height;
                video->height = t;
            }
        }
    }
    if (!(video->duration > 0 && isfinite(video->duration) && video->width >= 1 && video->height >= 1 &&
          (double)video->width * video->height <= 100000000.0)) {
        *reason = "Invalid or oversized video";
        VideoClose(video);
        return 0;
    }
    return 1;
}

static AVCodecContext *OpenDecoder(Video *video) {
    AVStream *stream = video->format->streams[video->video_index];
    const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!decoder) return NULL;
    AVCodecContext *context = avcodec_alloc_context3(decoder);
    if (!context) return NULL;
    if (avcodec_parameters_to_context(context, stream->codecpar) < 0) { avcodec_free_context(&context); return NULL; }
    context->thread_count = 0;
    if (avcodec_open2(context, decoder, NULL) < 0) { avcodec_free_context(&context); return NULL; }
    return context;
}

// Decode the frame shown at the requested time: the last one presented at or before it, or the
// first frame if the track starts later. actual receives the time of the frame returned.
static uint8_t *ExtractFrame(Video *video, AVCodecContext *decoder, double second, int target_w, int target_h, double *actual, int *deep) {
    AVStream *stream = video->format->streams[video->video_index];
    double tick = av_q2d(stream->time_base);
    int64_t origin = av_rescale_q(video->origin, AV_TIME_BASE_Q, stream->time_base);
    // Allow half a millisecond, since containers round frame times to their time base.
    int64_t target = (int64_t)floor(second / tick + fmin(.5, .0005 / tick)) + origin;
    if (target < 0) target = 0;
    int64_t start = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    AVPacket *packet = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    AVFrame *chosen = av_frame_alloc();
    int have_chosen = 0;
    int64_t chosenTime = 0;
    for (int retry = 0;; retry = 1) {
        // ponytail: a retry seeks one second before the first frame, which assumes a smaller decode delay.
        int64_t from = retry ? start - av_rescale_q(AV_TIME_BASE, AV_TIME_BASE_Q, stream->time_base) : target;
        if (av_seek_frame(video->format, video->video_index, from, AVSEEK_FLAG_BACKWARD) < 0)
            av_seek_frame(video->format, video->video_index, start, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(decoder);
        av_frame_unref(chosen);
        have_chosen = 0;
        int finished = 0;
        while (!finished) {
            int eof = av_read_frame(video->format, packet) < 0;
            if (!eof && packet->stream_index != video->video_index) { av_packet_unref(packet); continue; }
            // At end of file, drain the reordered frames the decoder still holds.
            int sent = avcodec_send_packet(decoder, eof ? NULL : packet);
            av_packet_unref(packet);
            while (sent >= 0 && avcodec_receive_frame(decoder, frame) == 0) {
                int64_t ts = frame->best_effort_timestamp;
                if (ts == AV_NOPTS_VALUE) ts = frame->pts;
                if (ts == AV_NOPTS_VALUE) continue;
                if (have_chosen && ts > target) { finished = 1; break; }
                if (!have_chosen || ts >= chosenTime) {
                    av_frame_unref(chosen);
                    av_frame_move_ref(chosen, frame);
                    have_chosen = 1;
                    chosenTime = ts;
                }
                if (ts > target) { finished = 1; break; }
            }
            if (eof) break;
        }
        // A seek can land past the shown frame, or where nothing decodes (transport streams seek
        // by timestamp, not keyframe). Then decode once more from the start of the file.
        if (retry || (have_chosen && (chosenTime <= target || chosenTime <= start))) break;
    }
    uint8_t *bytes = NULL;
    if (have_chosen) {
        const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(chosen->format);
        if (deep) *deep = desc && desc->comp[0].depth > 8;
        int wide = deep && *deep;
        int stride = wide ? 6 : 4;
        int swap = video->rotation == 90 || video->rotation == 270;
        int w = swap ? target_h : target_w, h = swap ? target_w : target_h;
        size_t size = (size_t)w * h * stride;
        struct SwsContext *sws = sws_getContext(chosen->width, chosen->height, chosen->format,
            w, h, wide ? AV_PIX_FMT_RGB48BE : AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
        if (sws) {
            uint8_t *src = malloc(size + AV_INPUT_BUFFER_PADDING_SIZE);
            uint8_t *planes[4] = { src };
            int strides[4] = { w * stride };
            if (src && sws_scale(sws, (const uint8_t *const *)chosen->data, chosen->linesize,
                                0, chosen->height, planes, strides) == h) {
                *actual = (chosenTime - origin) * tick;
                if (!video->rotation) {
                    bytes = src;
                    src = NULL;
                } else if ((bytes = malloc(size))) {
                    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
                        int dx = video->rotation == 90 ? y : swap ? h-1-y : w-1-x;
                        int dy = video->rotation == 90 ? w-1-x : swap ? x : h-1-y;
                        memcpy(bytes + (dy * target_w + dx) * stride, src + (y * w + x) * stride, stride);
                    }
                }
            }
            free(src);
            sws_freeContext(sws);
        }
    }
    av_frame_free(&chosen);
    av_frame_free(&frame);
    av_packet_free(&packet);
    return bytes;
}

// Cairo accepts only 8-bit channels. Keep deep single frames in RGB48 through PNG encoding.
static JVal *DeepPNG(uint8_t *bytes, int width, int height, const char *path, const char *caption) {
    AVCodecContext *encoder = avcodec_alloc_context3(avcodec_find_encoder(AV_CODEC_ID_PNG));
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    JVal *result = NULL;
    if (encoder && frame && packet) {
        encoder->width = frame->width = width;
        encoder->height = frame->height = height;
        encoder->pix_fmt = frame->format = AV_PIX_FMT_RGB48BE;
        encoder->time_base = (AVRational){1, 1};
        frame->data[0] = bytes;
        frame->linesize[0] = width * 6;
        if (avcodec_open2(encoder, NULL, NULL) >= 0 && avcodec_send_frame(encoder, frame) >= 0 &&
            avcodec_receive_packet(encoder, packet) >= 0) {
            GByteArray *png = g_byte_array_append(g_byte_array_new(), packet->data, packet->size);
            result = DeliverPNG(png, width, height, path, caption);
        }
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&encoder);
    free(bytes);
    return result ? result : Failure("Cannot encode 16-bit PNG");
}

static void DrawLabel(cairo_t *cr, double x, double y, const char *text) {
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans Bold 12");
    pango_layout_set_font_description(layout, font);
    pango_layout_set_text(layout, text, -1);
    cairo_set_source_rgba(cr, 1, 1, 1, 1);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(font);
    g_object_unref(layout);
}

static JVal *Frames(Video *video, JVal *args) {
    JVal *selected = jget(args, "seconds");
    if (!selected) selected = jget(args, "frames");
    int count = selected ? selected->count : (int)jgetn(args, "count", 12);
    if (count <= 0) return Failure("Expected at least one frame");
    int columns = (int)jgetn(args, "columns", 4);
    if (columns > count) columns = count;
    if (columns < 1) columns = 1;
    int rows = (count + columns - 1) / columns;
    int byFrames = jget(args, "frames") != NULL;
    if (byFrames && video->fps <= 0) return Failure("Missing nominal frame rate");
    double edge = jgetn(args, "maxSize", count == 1 ? 8192 : 320);
    double width = video->width, height = video->height;
    double scale = edge / (width > height ? width : height);
    if (scale > 1.0) scale = 1.0;
    int w = (int)ceil(width * scale), h = (int)ceil(height * scale);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    int tile = h + (count > 1 ? 22 : 0);
    if ((double)w * columns * tile * rows > 32000000.0) return Failure("Sheet exceeds 32 megapixels");
    double *times = calloc((size_t)count, sizeof(double));
    for (int i = 0; i < count; i++) {
        double second;
        if (selected) {
            if (selected->items[i]->kind != J_NUM) { free(times); return Failure("Frame outside clip"); }
            second = selected->items[i]->num;
        } else second = video->duration * (i + 0.5) / count;
        if (byFrames) second /= video->fps;
        if (!isfinite(second) || second < 0 || second >= video->duration) { free(times); return Failure("Frame outside clip"); }
        times[i] = second;
    }
    AVCodecContext *decoder = OpenDecoder(video);
    if (!decoder) { free(times); return Failure("Cannot open video decoder"); }
    JVal *result = NULL;
    if (count == 1) {
        double actual = times[0];
        int deep = 0;
        uint8_t *pixels = ExtractFrame(video, decoder, times[0], w, h, &actual, &deep);
        if (pixels) {
            char caption[64];
            g_snprintf(caption, sizeof caption, "%.3f s", actual);
            result = deep ? DeepPNG(pixels, w, h, jgets(args, "output"), caption)
                          : DeliverPixels(pixels, w, h, jgets(args, "output"), caption);
        }
    }
    if (!result) {
        int sheet_w = w * columns, sheet_h = tile * rows;
        uint8_t *sheet = malloc((size_t)sheet_w * (size_t)sheet_h * 4);
        if (!sheet) { avcodec_free_context(&decoder); free(times); return Failure("Cannot allocate contact sheet"); }
        for (size_t i = 0; i < (size_t)sheet_w * sheet_h; i++) {
            sheet[i * 4 + 0] = 20;
            sheet[i * 4 + 1] = 15;
            sheet[i * 4 + 2] = 15;
            sheet[i * 4 + 3] = 255;
        }
        GString *labels = g_string_new("");
        for (int i = 0; i < count; i++) {
            double actual = times[i];
            uint8_t *pixels = ExtractFrame(video, decoder, times[i], w, h, &actual, NULL);
            if (!pixels) { result = Failure("Frame unavailable"); break; }
            int column = i % columns, row = i / columns;
            for (int y = 0; y < h; y++)
                memcpy(sheet + ((size_t)(row * tile + y) * sheet_w + (size_t)column * w) * 4,
                       pixels + (size_t)y * w * 4, (size_t)w * 4);
            free(pixels);
            char label[64];
            g_snprintf(label, sizeof label, "%.3f s", actual);
            if (i) g_string_append(labels, ", ");
            g_string_append(labels, label);
            cairo_surface_t *surface = cairo_image_surface_create_for_data(sheet, CAIRO_FORMAT_ARGB32, sheet_w, sheet_h, sheet_w * 4);
            cairo_t *cr = cairo_create(surface);
            DrawLabel(cr, (double)column * w + 5, (double)row * tile + h + 3, label);
            cairo_destroy(cr);
            cairo_surface_destroy(surface);
        }
        if (!result) result = DeliverPixels(sheet, sheet_w, sheet_h, jgets(args, "output"), labels->str);
        else free(sheet);
        g_string_free(labels, TRUE);
    }
    avcodec_free_context(&decoder);
    free(times);
    return result;
}

// ---- transcode ----

static AVCodecContext *OpenEncoder(const char *name, AVCodecParameters *source, AVRational time_base,
                                   AVRational framerate, int64_t bitrate, int global_header, JVal *args,
                                   int vaapi, AVBufferRef *hw_device, char **reason) {
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    if (!codec) { *reason = g_strdup_printf("Missing encoder %s", name); return NULL; }
    AVCodecContext *context = avcodec_alloc_context3(codec);
    context->width = source->width;
    context->height = source->height;
    context->time_base = time_base;
    context->framerate = framerate;
    context->bit_rate = bitrate;
    context->gop_size = 12;
    context->max_b_frames = 0;
    context->thread_count = 1;
    context->flags |= AV_CODEC_FLAG_FRAME_DURATION;
    if (global_header) context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (vaapi) {
        context->pix_fmt = AV_PIX_FMT_VAAPI;
        context->profile = strcmp(name, "hevc_vaapi") == 0 ? AV_PROFILE_HEVC_MAIN : AV_PROFILE_H264_HIGH;
        AVBufferRef *frames = av_hwframe_ctx_alloc(hw_device);
        if (!frames) { avcodec_free_context(&context); *reason = g_strdup("Cannot allocate hardware frames"); return NULL; }
        AVHWFramesContext *framesCtx = (AVHWFramesContext *)frames->data;
        framesCtx->format = AV_PIX_FMT_VAAPI;
        framesCtx->sw_format = AV_PIX_FMT_NV12;
        framesCtx->width = source->width;
        framesCtx->height = source->height;
        framesCtx->initial_pool_size = 16;
        if (av_hwframe_ctx_init(frames) < 0) {
            av_buffer_unref(&frames);
            avcodec_free_context(&context);
            *reason = g_strdup("Cannot initialize hardware frames");
            return NULL;
        }
        context->hw_frames_ctx = frames;
    } else {
        context->pix_fmt = AV_PIX_FMT_YUV420P;
        if (strcmp(name, "libx264") == 0) {
            av_opt_set(context->priv_data, "preset", jgetb(args, "preferSpeed", 1) ? "veryfast" : "medium", 0);
            av_opt_set(context->priv_data, "crf", jgetb(args, "preferSpeed", 1) ? "20" : "18", 0);
        } else if (strcmp(name, "libx265") == 0) {
            av_opt_set(context->priv_data, "preset", jgetb(args, "preferSpeed", 1) ? "veryfast" : "medium", 0);
            av_opt_set(context->priv_data, "crf", jgetb(args, "preferSpeed", 1) ? "24" : "22", 0);
            av_opt_set(context->priv_data, "x265-params", "log-level=error", 0);
        }
    }
    if (avcodec_open2(context, codec, NULL) < 0) {
        avcodec_free_context(&context);
        *reason = g_strdup("Cannot open video encoder");
        return NULL;
    }
    return context;
}

typedef struct {
    AVFormatContext *output;
    AVStream *video, *audio;
    AVCodecContext *venc, *aenc;
    struct SwsContext *sws;
    struct SwrContext *swr;
    AVFrame *vframe, *aframe;
    AVPacket *packet;
    int64_t vpts, apts, origin, shift, audio_left;
    const char *error;
    AVAudioFifo *fifo;
    int vaapi;
} Sink;

static int WriteReady(Sink *sink) {
    for (;;) {
        AVPacket *packet = sink->packet;
        av_packet_unref(packet);
        int video = avcodec_receive_packet(sink->venc, packet);
        if (video == 0) {
            packet->stream_index = sink->video->index;
            av_packet_rescale_ts(packet, sink->venc->time_base, sink->video->time_base);
            if (av_interleaved_write_frame(sink->output, packet) < 0) { sink->error = "Cannot write video frame"; return 0; }
            continue;
        }
        if (video != AVERROR(EAGAIN)) break;
        break;
    }
    if (sink->aenc) {
        for (;;) {
            AVPacket *packet = sink->packet;
            av_packet_unref(packet);
            int audio = avcodec_receive_packet(sink->aenc, packet);
            if (audio == 0) {
                packet->stream_index = sink->audio->index;
                av_packet_rescale_ts(packet, sink->aenc->time_base, sink->audio->time_base);
                if (av_interleaved_write_frame(sink->output, packet) < 0) { sink->error = "Cannot write audio frame"; return 0; }
                continue;
            }
            break;
        }
    }
    return 1;
}

static int EncodeVideo(Sink *sink, AVFrame *decoded) {
    AVFrame *frame = sink->vframe;
    av_frame_unref(frame);
    frame->width = sink->venc->width;
    frame->height = sink->venc->height;
    // The encoder uses the source time base, so source timestamps carry over. Fill a missing
    // one from the nominal rate and keep the sequence strictly increasing for the muxer.
    int64_t pts = decoded->best_effort_timestamp;
    int64_t step = FFMAX(1, av_rescale_q(1, av_inv_q(sink->venc->framerate), sink->venc->time_base));
    if (pts != AV_NOPTS_VALUE) pts += sink->shift - av_rescale_q(sink->origin, AV_TIME_BASE_Q, sink->venc->time_base);
    if (pts == AV_NOPTS_VALUE) pts = sink->vpts == AV_NOPTS_VALUE ? 0 : sink->vpts + step;
    else if (sink->vpts != AV_NOPTS_VALUE && sink->vpts - pts > step) {
        // The clock restarted, as in joined transport streams. Move the rest to follow on.
        sink->shift += sink->vpts + step - pts;
        pts = sink->vpts + step;
    } else if (sink->vpts != AV_NOPTS_VALUE && pts <= sink->vpts) pts = sink->vpts + 1;
    sink->vpts = pts;
    if (sink->vaapi) {
        frame->format = AV_PIX_FMT_NV12;
        if (av_frame_get_buffer(frame, 0) < 0) { sink->error = "Cannot allocate video frame"; return 0; }
        if (!sink->sws) {
            sink->sws = sws_getContext(decoded->width, decoded->height, decoded->format,
                sink->venc->width, sink->venc->height, AV_PIX_FMT_NV12, SWS_BILINEAR, NULL, NULL, NULL);
            if (!sink->sws) { sink->error = "Cannot scale video"; return 0; }
        }
        sws_scale(sink->sws, (const uint8_t *const *)decoded->data, decoded->linesize, 0, decoded->height,
                  frame->data, frame->linesize);
        frame->pts = pts;
        frame->duration = decoded->duration;
        AVFrame *hw = av_frame_alloc();
        if (!hw) { sink->error = "Cannot allocate hardware frame"; return 0; }
        int status = av_hwframe_get_buffer(sink->venc->hw_frames_ctx, hw, 0);
        if (status >= 0) status = av_hwframe_transfer_data(hw, frame, 0);
        if (status < 0) {
            av_frame_free(&hw);
            sink->error = "Cannot upload hardware frame";
            return 0;
        }
        hw->pts = frame->pts;
        hw->duration = frame->duration;
        int sent = avcodec_send_frame(sink->venc, hw);
        av_frame_free(&hw);
        if (sent < 0) { sink->error = "Encoder rejected video frame"; return 0; }
        return WriteReady(sink);
    }
    frame->format = sink->venc->pix_fmt;
    if (av_frame_get_buffer(frame, 0) < 0) { sink->error = "Cannot allocate video frame"; return 0; }
    if (!sink->sws) {
        sink->sws = sws_getContext(decoded->width, decoded->height, decoded->format,
            sink->venc->width, sink->venc->height, sink->venc->pix_fmt, SWS_BILINEAR, NULL, NULL, NULL);
        if (!sink->sws) { sink->error = "Cannot scale video"; return 0; }
    }
    sws_scale(sink->sws, (const uint8_t *const *)decoded->data, decoded->linesize, 0, decoded->height,
              frame->data, frame->linesize);
    frame->pts = pts;
    frame->duration = decoded->duration;
    if (avcodec_send_frame(sink->venc, frame) < 0) { sink->error = "Encoder rejected video frame"; return 0; }
    return WriteReady(sink);
}

static int DrainAudio(Sink *sink) {
    int frame_size = sink->aenc->frame_size > 0 ? sink->aenc->frame_size : 1024;
    while (av_audio_fifo_size(sink->fifo) >= frame_size) {
        AVFrame *frame = sink->aframe;
        av_frame_unref(frame);
        frame->format = sink->aenc->sample_fmt;
        frame->sample_rate = sink->aenc->sample_rate;
        av_channel_layout_copy(&frame->ch_layout, &sink->aenc->ch_layout);
        frame->nb_samples = frame_size;
        if (av_frame_get_buffer(frame, 0) < 0) { sink->error = "Cannot allocate audio frame"; return 0; }
        av_audio_fifo_read(sink->fifo, (void **)frame->data, frame_size);
        frame->pts = sink->apts;
        sink->apts += frame_size;
        if (avcodec_send_frame(sink->aenc, frame) < 0) { sink->error = "Encoder rejected audio frame"; return 0; }
        if (!WriteReady(sink)) return 0;
    }
    return 1;
}

// A NULL frame flushes the samples still inside the resampler.
static int EncodeAudio(Sink *sink, AVFrame *decoded, AVRational time_base) {
    // Start at the first decoded sample's time so a late or early audio track keeps its offset.
    if (decoded && sink->apts == AV_NOPTS_VALUE) {
        int64_t ts = decoded->best_effort_timestamp;
        sink->apts = ts == AV_NOPTS_VALUE ? 0 : av_rescale_q(ts, time_base, sink->aenc->time_base) -
            av_rescale_q(sink->origin, AV_TIME_BASE_Q, sink->aenc->time_base);
    }
    int capacity = swr_get_out_samples(sink->swr, decoded ? decoded->nb_samples : 0);
    if (capacity < 1) capacity = 1;
    uint8_t **out = NULL;
    int line_size = 0;
    if (av_samples_alloc_array_and_samples(&out, &line_size, sink->aenc->ch_layout.nb_channels,
            capacity, sink->aenc->sample_fmt, 0) < 0) {
        sink->error = "Cannot allocate audio buffer";
        return 0;
    }
    int converted = swr_convert(sink->swr, out, capacity,
        decoded ? (const uint8_t **)decoded->data : NULL, decoded ? decoded->nb_samples : 0);
    if (converted < 0) { sink->error = "Cannot convert audio"; av_freep(&out[0]); av_freep(&out); return 0; }
    if (converted > sink->audio_left) converted = (int)sink->audio_left;
    if (converted > 0 && av_audio_fifo_write(sink->fifo, (void **)out, converted) != converted) {
        sink->error = "Cannot buffer audio";
        av_freep(&out[0]);
        av_freep(&out);
        return 0;
    }
    sink->audio_left -= converted;
    av_freep(&out[0]);
    av_freep(&out);
    return DrainAudio(sink);
}

static int FlushEncoder(Sink *sink, AVCodecContext *encoder) {
    avcodec_send_frame(encoder, NULL);
    for (;;) {
        AVPacket *packet = sink->packet;
        av_packet_unref(packet);
        int result = avcodec_receive_packet(encoder, packet);
        if (result != 0) break;
        AVStream *stream = encoder == sink->venc ? sink->video : sink->audio;
        packet->stream_index = stream->index;
        av_packet_rescale_ts(packet, encoder->time_base, stream->time_base);
        if (av_interleaved_write_frame(sink->output, packet) < 0) { sink->error = "Cannot write final frame"; return 0; }
    }
    return 1;
}

static JVal *TranscodeRun(Video *video, JVal *args, const char *path, const char *temp,
                          const char *codecName, int64_t bitrate, int vaapi, char **outReason) {
    AVFormatContext *input = video->format;
    AVStream *vstream = input->streams[video->video_index];
    AVStream *astream = video->audio_index >= 0 ? input->streams[video->audio_index] : NULL;
    JVal *result = NULL;
    char *reason = NULL;
    Sink sink;
    memset(&sink, 0, sizeof sink);
    sink.vpts = sink.apts = AV_NOPTS_VALUE;
    sink.origin = video->origin;
    AVCodecContext *vdec = NULL, *adec = NULL;
    AVPacket *packet = av_packet_alloc();
    AVFrame *decoded = av_frame_alloc(), *adecoded = av_frame_alloc();
    AVBufferRef *hw_device = NULL;
    int header = 1;
    int hevc = strcmp(codecName, "hevc") == 0;
    if (vaapi) {
        if (av_hwdevice_ctx_create(&hw_device, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", NULL, 0) < 0) {
            reason = g_strdup("No VAAPI device");
            goto failed;
        }
    }
    if (avformat_alloc_output_context2(&sink.output, NULL, "mp4", temp) < 0 || !sink.output) {
        reason = g_strdup("Cannot create writer");
        goto failed;
    }
    const char *encoderName = vaapi ? (hevc ? "hevc_vaapi" : "h264_vaapi") : (hevc ? "libx265" : "libx264");
    AVRational rate = vstream->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) rate = (AVRational){ 30, 1 };
    // Keep the source clock: a 1/fps base drops start offsets and variable frame rate gaps.
    AVRational vtime = vstream->time_base;
    sink.venc = OpenEncoder(encoderName, vstream->codecpar, vtime, rate, bitrate, header, args, vaapi, hw_device, &reason);
    if (!sink.venc) goto failed;
    sink.vaapi = vaapi;
    sink.video = avformat_new_stream(sink.output, NULL);
    if (!sink.video) { reason = g_strdup("Cannot create video stream"); goto failed; }
    sink.video->time_base = vtime;
    avcodec_parameters_from_context(sink.video->codecpar, sink.venc);
    sink.video->codecpar->codec_tag = 0;
    const AVPacketSideData *matrix = av_packet_side_data_get(vstream->codecpar->coded_side_data,
        vstream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (matrix) {
        AVCodecParameters *par = sink.video->codecpar;
        AVPacketSideData *copy = av_packet_side_data_new(&par->coded_side_data, &par->nb_coded_side_data,
            AV_PKT_DATA_DISPLAYMATRIX, matrix->size, 0);
        if (!copy) { reason = g_strdup("Cannot preserve video orientation"); goto failed; }
        memcpy(copy->data, matrix->data, matrix->size);
    }
    if (astream) {
        const AVCodec *aencoder = avcodec_find_encoder(AV_CODEC_ID_AAC);
        if (!aencoder) { reason = g_strdup("Missing AAC encoder"); goto failed; }
        sink.aenc = avcodec_alloc_context3(aencoder);
        sink.aenc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        sink.aenc->sample_rate = 48000;
        sink.aenc->bit_rate = 128000;
        av_channel_layout_default(&sink.aenc->ch_layout, 2);
        sink.aenc->time_base = (AVRational){ 1, 48000 };
        // Older AAC decoders return padding after the track end. Count output samples,
        // independently of the starting timestamp. Joined transport streams can reset time.
        sink.audio_left = INT64_MAX;
        if (astream->codecpar->codec_id == AV_CODEC_ID_AAC && astream->duration > 0 &&
            !(input->iformat->flags & AVFMT_TS_DISCONT))
            sink.audio_left = av_rescale_q(astream->duration, astream->time_base, sink.aenc->time_base);
        if (header) sink.aenc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        if (avcodec_open2(sink.aenc, aencoder, NULL) < 0) { reason = g_strdup("Cannot open AAC encoder"); goto failed; }
        sink.audio = avformat_new_stream(sink.output, NULL);
        if (!sink.audio) { reason = g_strdup("Cannot create audio stream"); goto failed; }
        sink.audio->time_base = (AVRational){ 1, 48000 };
        avcodec_parameters_from_context(sink.audio->codecpar, sink.aenc);
        sink.audio->codecpar->codec_tag = 0;
        AVChannelLayout inputLayout;
        if (av_channel_layout_copy(&inputLayout, &astream->codecpar->ch_layout) < 0 || inputLayout.nb_channels <= 0) {
            av_channel_layout_default(&inputLayout, astream->codecpar->ch_layout.nb_channels > 0
                ? astream->codecpar->ch_layout.nb_channels : 2);
        }
        if (swr_alloc_set_opts2(&sink.swr, &sink.aenc->ch_layout, sink.aenc->sample_fmt, sink.aenc->sample_rate,
                &inputLayout, astream->codecpar->format, astream->codecpar->sample_rate, 0, NULL) < 0 ||
            swr_init(sink.swr) < 0) {
            av_channel_layout_uninit(&inputLayout);
            reason = g_strdup("Cannot convert audio");
            goto failed;
        }
        av_channel_layout_uninit(&inputLayout);
    }
    if (sink.aenc) {
        sink.fifo = av_audio_fifo_alloc(sink.aenc->sample_fmt, sink.aenc->ch_layout.nb_channels, 4096);
        if (!sink.fifo) { reason = g_strdup("Cannot allocate audio buffer"); goto failed; }
    }
    if (avio_open(&sink.output->pb, temp, AVIO_FLAG_WRITE) < 0) { reason = g_strdup("Cannot create writer"); goto failed; }
    if (avformat_write_header(sink.output, NULL) < 0) { reason = g_strdup("Cannot start writer"); goto failed; }
    sink.packet = packet;
    sink.vframe = av_frame_alloc();
    sink.aframe = av_frame_alloc();
    {
        AVStream *stream = vstream;
        const AVCodec *decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!decoder) { reason = g_strdup("Missing video decoder"); goto failed; }
        vdec = avcodec_alloc_context3(decoder);
        avcodec_parameters_to_context(vdec, stream->codecpar);
        vdec->pkt_timebase = stream->time_base;
        if (avcodec_open2(vdec, decoder, NULL) < 0) { reason = g_strdup("Cannot open video decoder"); goto failed; }
        if (astream) {
            const AVCodec *adecoder = avcodec_find_decoder(astream->codecpar->codec_id);
            if (!adecoder) { reason = g_strdup("Missing audio decoder"); goto failed; }
            adec = avcodec_alloc_context3(adecoder);
            avcodec_parameters_to_context(adec, astream->codecpar);
            adec->pkt_timebase = astream->time_base;
            if (avcodec_open2(adec, adecoder, NULL) < 0) { reason = g_strdup("Cannot open audio decoder"); goto failed; }
        }
    }
    for (;;) {
        if (av_read_frame(input, packet) < 0) {
            avcodec_send_packet(vdec, NULL);
            if (adec) avcodec_send_packet(adec, NULL);
            for (;;) {
                int have = 0;
                while (avcodec_receive_frame(vdec, decoded) == 0) {
                    have = 1;
                    if (!EncodeVideo(&sink, decoded)) goto failed;
                }
                if (adec) while (avcodec_receive_frame(adec, adecoded) == 0) {
                    have = 1;
                    if (!EncodeAudio(&sink, adecoded, astream->time_base)) goto failed;
                }
                if (!have) break;
            }
            if (adec && !EncodeAudio(&sink, NULL, astream->time_base)) goto failed;
            break;
        }
        if (packet->stream_index == video->video_index) {
            if (avcodec_send_packet(vdec, packet) >= 0)
                while (avcodec_receive_frame(vdec, decoded) == 0) {
                    if (!EncodeVideo(&sink, decoded)) { av_packet_unref(packet); goto failed; }
                }
        } else if (astream && packet->stream_index == video->audio_index) {
            if (adec && avcodec_send_packet(adec, packet) >= 0)
                while (avcodec_receive_frame(adec, adecoded) == 0) {
                    if (!EncodeAudio(&sink, adecoded, astream->time_base)) { av_packet_unref(packet); goto failed; }
                }
        }
        av_packet_unref(packet);
    }
    if (sink.aenc && sink.fifo) {
        int remaining = av_audio_fifo_size(sink.fifo);
        if (remaining > 0) {
            // The AAC encoder takes a short last frame, so the track ends with the source.
            AVFrame *frame = sink.aframe;
            av_frame_unref(frame);
            frame->format = sink.aenc->sample_fmt;
            frame->sample_rate = sink.aenc->sample_rate;
            av_channel_layout_copy(&frame->ch_layout, &sink.aenc->ch_layout);
            frame->nb_samples = remaining;
            if (av_frame_get_buffer(frame, 0) < 0) { reason = g_strdup("Cannot allocate audio frame"); goto failed; }
            av_audio_fifo_read(sink.fifo, (void **)frame->data, remaining);
            frame->pts = sink.apts;
            sink.apts += remaining;
            if (avcodec_send_frame(sink.aenc, frame) < 0) { reason = g_strdup("Encoder rejected audio frame"); goto failed; }
            if (!WriteReady(&sink)) goto failed;
        }
    }
    if (!FlushEncoder(&sink, sink.venc)) goto failed;
    if (sink.aenc && !FlushEncoder(&sink, sink.aenc)) goto failed;
    if (av_write_trailer(sink.output) < 0) { reason = g_strdup("Finalization failed"); goto failed; }
    avio_closep(&sink.output->pb);
    if (link(temp, path) != 0) { reason = g_strdup("Cannot publish completed video"); goto failed; }
    result = jobj();
    jsetstr(result, "output", path);
    jsetstr(result, "codec", codecName);
    jsetbool(result, "hardware", vaapi ? 1 : 0);
    goto done;

failed:
    if (!result && outReason) *outReason = g_strdup(reason ? reason : sink.error ? sink.error : "Transcode failed");
done:
    if (hw_device) av_buffer_unref(&hw_device);
    g_free(reason);
    if (sink.output) {
        if (sink.output->pb) avio_closep(&sink.output->pb);
        avformat_free_context(sink.output);
    }
    if (sink.venc) avcodec_free_context(&sink.venc);
    if (sink.aenc) avcodec_free_context(&sink.aenc);
    if (vdec) avcodec_free_context(&vdec);
    if (adec) avcodec_free_context(&adec);
    if (sink.sws) sws_freeContext(sink.sws);
    if (sink.swr) swr_free(&sink.swr);
    if (sink.fifo) av_audio_fifo_free(sink.fifo);
    if (sink.vframe) av_frame_free(&sink.vframe);
    if (sink.aframe) av_frame_free(&sink.aframe);
    av_frame_free(&decoded);
    av_frame_free(&adecoded);
    av_packet_free(&packet);
    return result;
}

static JVal *Transcode(Video *video, JVal *args) {
    const char *path = jgets(args, "output");
    if (!path || !g_path_is_absolute(path) || g_file_test(path, G_FILE_TEST_EXISTS))
        return Failure("Expected new absolute output path");
    const char *codecName = jgets(args, "codec");
    if (!codecName || (strcmp(codecName, "h264") != 0 && strcmp(codecName, "hevc") != 0))
        return Failure("Expected h264 or hevc");
    double bitrateValue = jgetn(args, "bitrate", 6000000);
    if (bitrateValue < 64000 || bitrateValue > 200000000) return Failure("Invalid bitrate");
    int64_t bitrate = (int64_t)bitrateValue;
    char *uuid = g_uuid_string_random();
    char *dir = g_path_get_dirname(path);
    char *temp = g_strdup_printf("%s/%s.mp4", dir, uuid);
    g_free(uuid);
    g_free(dir);
    char *reason = NULL;
    JVal *result = TranscodeRun(video, args, path, temp, codecName, bitrate, 1, &reason);
    if (!result) {
        // Hardware encoders are optional: fall back to software when VAAPI is unavailable.
        // Reopen the input: a seek to zero skips audio that starts before the first video keyframe.
        g_free(reason);
        reason = NULL;
        const char *problem = "Cannot open media";
        VideoClose(video);
        if (VideoOpen(jgets(args, "path"), video, &problem))
            result = TranscodeRun(video, args, path, temp, codecName, bitrate, 0, &reason);
        else reason = g_strdup(problem);
    }
    unlink(temp);
    g_free(temp);
    if (!result) {
        result = Failure(reason ? reason : "Transcode failed");
        g_free(reason);
    }
    return result;
}

// ---- entry ----

JVal *MediaCall(const char *name, JVal *args) {
    if (strcmp(name, "image_thumbnails") == 0) return Batch(args);
    char *path = InputPath(args);
    if (!path) return Failure("Expected an absolute regular file path");
    if (strcmp(name, "media_probe") == 0) {
        JVal *image = ProbeImage(path);
        if (image) { g_free(path); return image; }
    }
    Video video;
    const char *reason = NULL;
    if (!VideoOpen(path, &video, &reason)) { g_free(path); return Failure(reason ? reason : "Cannot open media"); }
    JVal *result = NULL;
    if (strcmp(name, "film_frames") == 0) result = Frames(&video, args);
    else if (strcmp(name, "media_transcode") == 0) result = Transcode(&video, args);
    else if (strcmp(name, "media_probe") == 0) {
        result = jobj();
        jsetstr(result, "type", "video");
        jsetnum(result, "width", video.width);
        jsetnum(result, "height", video.height);
        jsetnum(result, "duration", video.duration);
        jsetnum(result, "fps", video.fps);
        jsetstr(result, "codec", video.codec ? video.codec : "unknown");
        jsetnum(result, "audioTracks", video.audio_tracks);
    } else {
        result = Failure("Unsupported operation");
    }
    VideoClose(&video);
    g_free(path);
    return result;
}
