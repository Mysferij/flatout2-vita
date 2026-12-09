#if defined(__vita__)
#include <string.h>
#include <sys/stat.h>
#include <SDL2/SDL.h>
#include <psp2/ctrl.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>

char g_vita_last_xmv_path[512];
volatile int g_vita_ffmpeg_playing;
extern void nv2a_gl_present_yuv420(const uint8_t *y_p, int y_stride, const uint8_t *u_p, int u_stride, const uint8_t *v_p, int v_stride, uint32_t w, uint32_t h);
extern void nv2a_gl_push_bg_yuv420(const uint8_t *y_p, int y_stride, const uint8_t *u_p, int u_stride, const uint8_t *v_p, int v_stride, uint32_t w, uint32_t h);
extern void nv2a_gl_stop_rgba(void);
extern void nv2a_gl_stop_bg(void);
extern int xbox_gil_suspend(void);
extern void xbox_gil_resume(int depth);

static SceUID s_bg_xmv_tid = -1;
static volatile int s_bg_xmv_run = 0;
static char s_bg_xmv_path[512];

static int fo2_bg_xmv_worker(SceSize argc, void *arg)
{
    (void)argc; (void)arg;
    char url[600];
    snprintf(url, sizeof(url), "file:%s", s_bg_xmv_path);
    while (__atomic_load_n(&s_bg_xmv_run, __ATOMIC_ACQUIRE)) {
        AVFormatContext *fmt = NULL; AVCodecContext *vctx = NULL;
        AVFrame *frame = NULL; AVPacket *pkt = NULL; int vstream = -1;
        if (avformat_open_input(&fmt, url, NULL, NULL) < 0) { sceKernelDelayThread(50000); continue; }
        for (unsigned i = 0; i < fmt->nb_streams; i++)
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { vstream = (int)i; break; }
        if (vstream >= 0) {
            const AVCodec *vc = avcodec_find_decoder(fmt->streams[vstream]->codecpar->codec_id);
            if (vc) {
                vctx = avcodec_alloc_context3(vc);
                avcodec_parameters_to_context(vctx, fmt->streams[vstream]->codecpar);
                if (avcodec_open2(vctx, vc, NULL) < 0) { avcodec_free_context(&vctx); vstream = -1; }
            }
        }
        if (vstream < 0 || !vctx) { if (fmt) avformat_close_input(&fmt); break; }
        frame = av_frame_alloc(); pkt = av_packet_alloc();
        double fps = av_q2d(fmt->streams[vstream]->avg_frame_rate);
        if (fps < 1.0 || fps > 120.0) fps = 29.97;
        uint64_t frame_us = (uint64_t)(1000000.0 / fps), t0 = sceKernelGetProcessTimeWide(), frame_idx = 0;
        while (__atomic_load_n(&s_bg_xmv_run, __ATOMIC_ACQUIRE) && av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == vstream && avcodec_send_packet(vctx, pkt) == 0) {
                while (__atomic_load_n(&s_bg_xmv_run, __ATOMIC_ACQUIRE) && avcodec_receive_frame(vctx, frame) == 0) {
                    if (frame_idx == 0) t0 = sceKernelGetProcessTimeWide();
                    uint64_t target_us = frame_idx * frame_us, now_us = sceKernelGetProcessTimeWide() - t0;
                    frame_idx++;
                    if (target_us > now_us) sceKernelDelayThread((SceUInt)(target_us - now_us));
                    nv2a_gl_push_bg_yuv420(frame->data[0], frame->linesize[0], frame->data[1], frame->linesize[1], frame->data[2], frame->linesize[2], (uint32_t)vctx->width, (uint32_t)vctx->height);
                }
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt); av_frame_free(&frame); avcodec_free_context(&vctx); avformat_close_input(&fmt);
    }
    nv2a_gl_stop_bg();
    return 0;
}

void fo2_stop_bg_xmv_if_running(void)
{
    if (__atomic_load_n(&s_bg_xmv_run, __ATOMIC_ACQUIRE) || s_bg_xmv_tid >= 0) {
        __atomic_store_n(&s_bg_xmv_run, 0, __ATOMIC_RELEASE);
        if (s_bg_xmv_tid >= 0) {
            SceUInt timeout = 500000;
            sceKernelWaitThreadEnd(s_bg_xmv_tid, NULL, &timeout);
            sceKernelDeleteThread(s_bg_xmv_tid);
            s_bg_xmv_tid = -1;
        }
        nv2a_gl_stop_bg();
    }
}
static void fo2_play_xmv_native_ffmpeg(const char *path)
{
    const char *base = strrchr(path, '/'); base = base ? (base + 1) : path;
    if (strncmp(base, "bg_", 3) == 0) {
        if (__atomic_load_n(&s_bg_xmv_run, __ATOMIC_ACQUIRE) && strcmp(s_bg_xmv_path, path) == 0) return;
        fo2_stop_bg_xmv_if_running();
        snprintf(s_bg_xmv_path, sizeof(s_bg_xmv_path), "%s", path);
        __atomic_store_n(&s_bg_xmv_run, 1, __ATOMIC_RELEASE);
        s_bg_xmv_tid = sceKernelCreateThread("fo2_bg_xmv", fo2_bg_xmv_worker, 0x10000100, 0x20000, 0, 0, NULL);
        if (s_bg_xmv_tid >= 0) sceKernelStartThread(s_bg_xmv_tid, 0, NULL);
        return;
    }
    fo2_stop_bg_xmv_if_running();
    AVFormatContext *fmt = NULL; AVCodecContext *vctx = NULL, *actx = NULL; struct SwrContext *swr = NULL;
    AVFrame *frame = NULL; AVPacket *pkt = NULL; int vstream = -1, astream = -1; SDL_AudioDeviceID adev = 2;
    struct stat st; int is_short_logo = (stat(path, &st) == 0 && st.st_size > 0 && st.st_size < 3 * 1024 * 1024);
    char url[600]; snprintf(url, sizeof(url), "file:%s", path);
    if (avformat_open_input(&fmt, url, NULL, NULL) < 0) return;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        AVCodecParameters *par = fmt->streams[i]->codecpar;
        if (par->codec_type == AVMEDIA_TYPE_VIDEO && vstream < 0) vstream = (int)i;
        else if (par->codec_type == AVMEDIA_TYPE_AUDIO && astream < 0) astream = (int)i;
    }
    if (vstream >= 0) {
        const AVCodec *vc = avcodec_find_decoder(fmt->streams[vstream]->codecpar->codec_id);
        if (vc) { vctx = avcodec_alloc_context3(vc); avcodec_parameters_to_context(vctx, fmt->streams[vstream]->codecpar); if (avcodec_open2(vctx, vc, NULL) < 0) { avcodec_free_context(&vctx); vstream = -1; } }
    }
    if (astream >= 0) {
        const AVCodec *ac = avcodec_find_decoder(fmt->streams[astream]->codecpar->codec_id);
        if (ac) { actx = avcodec_alloc_context3(ac); avcodec_parameters_to_context(actx, fmt->streams[astream]->codecpar); if (avcodec_open2(actx, ac, NULL) < 0) { avcodec_free_context(&actx); astream = -1; } }
    }
    frame = av_frame_alloc(); pkt = av_packet_alloc();
    sceKernelDelayThread(40000); SDL_ClearQueuedAudio(adev);
    if (actx) {
        if (actx->ch_layout.nb_channels <= 0) av_channel_layout_default(&actx->ch_layout, 2);
        if (actx->sample_rate <= 0) actx->sample_rate = 48000;
        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, 48000, &actx->ch_layout, actx->sample_fmt, actx->sample_rate, 0, NULL) == 0 && swr_init(swr) < 0) { swr_free(&swr); swr = NULL; }
    }
    if (is_short_logo && astream >= 0 && actx && swr) {
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == astream && avcodec_send_packet(actx, pkt) == 0) {
                while (avcodec_receive_frame(actx, frame) == 0) {
                    int out_s = av_rescale_rnd(swr_get_delay(swr, actx->sample_rate) + frame->nb_samples, 48000, actx->sample_rate, AV_ROUND_UP);
                    int16_t tmp[4096 * 2]; if (out_s > 4096) out_s = 4096; uint8_t *op = (uint8_t *)tmp;
                    int conv = swr_convert(swr, &op, out_s, (const uint8_t **)frame->extended_data, frame->nb_samples);
                    if (conv > 0) SDL_QueueAudio(adev, tmp, (Uint32)(conv * 4));
                }
            }
            av_packet_unref(pkt);
        }
        avformat_close_input(&fmt);
        if (avformat_open_input(&fmt, url, NULL, NULL) < 0) { av_packet_free(&pkt); av_frame_free(&frame); if (swr) swr_free(&swr); if (actx) avcodec_free_context(&actx); if (vctx) avcodec_free_context(&vctx); return; }
        astream = -1;
    }
    uint64_t t0 = sceKernelGetProcessTimeWide(), frame_idx = 0;
    double fps = (vstream >= 0) ? av_q2d(fmt->streams[vstream]->avg_frame_rate) : 29.97;
    if (fps < 1.0 || fps > 120.0) fps = 29.97;
    uint64_t frame_us = (uint64_t)(1000000.0 / fps);
    SceCtrlData pad; memset(&pad, 0, sizeof(pad)); sceCtrlPeekBufferPositive(0, &pad, 1); uint32_t prev_btn = pad.buttons;
    int done = 0;
    while (!done && av_read_frame(fmt, pkt) >= 0) {
        uint64_t elapsed_us = sceKernelGetProcessTimeWide() - t0;
        memset(&pad, 0, sizeof(pad)); sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t pressed = pad.buttons & ~prev_btn; prev_btn = pad.buttons;
        if (elapsed_us > 350000ULL && (pressed & (SCE_CTRL_START | SCE_CTRL_CROSS | SCE_CTRL_CIRCLE))) { done = 1; av_packet_unref(pkt); break; }
        if (pkt->stream_index == vstream && vctx && avcodec_send_packet(vctx, pkt) == 0) {
            while (avcodec_receive_frame(vctx, frame) == 0) {
                if (frame_idx == 0) t0 = sceKernelGetProcessTimeWide();
                uint64_t target_us = frame_idx * frame_us, now_us = sceKernelGetProcessTimeWide() - t0; frame_idx++;
                if (now_us > target_us + 25000ULL) continue;
                if (target_us > now_us) sceKernelDelayThread((SceUInt)(target_us - now_us));
                nv2a_gl_present_yuv420(frame->data[0], frame->linesize[0], frame->data[1], frame->linesize[1], frame->data[2], frame->linesize[2], (uint32_t)vctx->width, (uint32_t)vctx->height);
            }
        } else if (pkt->stream_index == astream && actx && swr && avcodec_send_packet(actx, pkt) == 0) {
            while (avcodec_receive_frame(actx, frame) == 0) {
                int out_s = av_rescale_rnd(swr_get_delay(swr, actx->sample_rate) + frame->nb_samples, 48000, actx->sample_rate, AV_ROUND_UP);
                int16_t tmp[4096 * 2]; if (out_s > 4096) out_s = 4096; uint8_t *op = (uint8_t *)tmp;
                int conv = swr_convert(swr, &op, out_s, (const uint8_t **)frame->extended_data, frame->nb_samples);
                if (conv > 0) SDL_QueueAudio(adev, tmp, (Uint32)(conv * 4));
            }
        }
        av_packet_unref(pkt);
    }
    SDL_ClearQueuedAudio(adev); nv2a_gl_stop_rgba();
    if (pkt) av_packet_free(&pkt); if (frame) av_frame_free(&frame); if (swr) swr_free(&swr);
    if (actx) avcodec_free_context(&actx); if (vctx) avcodec_free_context(&vctx); avformat_close_input(&fmt);
}
#endif
