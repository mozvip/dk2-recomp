#include "win32_hle.h"
#include "recomp_controller.h"
#include "recomp_log.h"

#include <SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool poll_movie_skip(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_QUIT) {
            win32_hle_shutdown();
            exit(0);
        }
        if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
            SDL_Keycode k = ev.key.keysym.sym;
            if (k == SDLK_ESCAPE || k == SDLK_SPACE || k == SDLK_RETURN || k == SDLK_KP_ENTER) {
                return true;
            }
        }
        if (ev.type == SDL_MOUSEBUTTONDOWN) {
            return true;
        }
        if (recomp_controller_is_skip_event(&ev)) {
            return true;
        }
    }
    return false;
}

void win32_play_movie(CpuState *c, uint32_t path_va) {
    if (!c || path_va == 0 || path_va >= c->mem_size) return;

    char guest_path[512];
    size_t gi = 0;
    while (gi + 1 < sizeof(guest_path) && path_va + gi < c->mem_size) {
        uint8_t ch = c->mem[path_va + gi];
        guest_path[gi] = (char)ch;
        if (ch == 0) break;
        gi++;
    }
    guest_path[sizeof(guest_path) - 1] = '\0';
    if (guest_path[0] == '\0') return;

    char host_path[1024];
    win32_resolve_guest_path(guest_path, host_path, sizeof(host_path));
    if (access(host_path, R_OK) != 0) {
        /* Fallback: look up basename under Data/Movies */
        const char *base = guest_path;
        for (const char *p = guest_path; *p; p++) {
            if (*p == '\\' || *p == '/') base = p + 1;
        }
        char fallback[512];
        snprintf(fallback, sizeof(fallback), "Data\\Movies\\%s", base);
        win32_resolve_guest_path(fallback, host_path, sizeof(host_path));
        if (access(host_path, R_OK) != 0) {
            LOG_WARN("movie", "Not found: '%s' (tried '%s')", guest_path, host_path);
            return;
        }
    }

    LOG_INFO("movie", "Playing '%s'", host_path);

    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, host_path, NULL, NULL) < 0) {
        LOG_ERROR("movie", "avformat_open_input failed for '%s'", host_path);
        return;
    }
    if (avformat_find_stream_info(fmt, NULL) < 0) {
        avformat_close_input(&fmt);
        return;
    }

    int vidx = -1, aidx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        enum AVMediaType mt = fmt->streams[i]->codecpar->codec_type;
        if (mt == AVMEDIA_TYPE_VIDEO && vidx < 0) vidx = (int)i;
        else if (mt == AVMEDIA_TYPE_AUDIO && aidx < 0) aidx = (int)i;
    }
    if (vidx < 0) {
        avformat_close_input(&fmt);
        return;
    }

    AVCodecContext *vctx = NULL;
    AVCodecContext *actx = NULL;
    struct SwsContext *sws = NULL;
    SwrContext *swr = NULL;
    SDL_AudioDeviceID adev = 0;
    uint32_t *rgba = NULL;
    uint8_t *abuf = NULL;
    size_t abuf_cap = 0;
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();

    const AVCodec *vdec = avcodec_find_decoder(fmt->streams[vidx]->codecpar->codec_id);
    if (!vdec) goto cleanup;
    vctx = avcodec_alloc_context3(vdec);
    if (!vctx || avcodec_parameters_to_context(vctx, fmt->streams[vidx]->codecpar) < 0 ||
        avcodec_open2(vctx, vdec, NULL) < 0) {
        goto cleanup;
    }

    /* DK2 EA TQI movies are stored at 320x480 with 2:1 non-square pixels (640x480 4:3 display). */
    int src_w = vctx->width;
    int src_h = vctx->height;
    int dst_w = (src_w > 0 && src_h > 0 && src_w < src_h) ? (src_w * 2) : src_w;
    int dst_h = src_h;
    if (dst_w <= 0 || dst_h <= 0) goto cleanup;

    rgba = (uint32_t *)calloc((size_t)dst_w * (size_t)dst_h, sizeof(uint32_t));
    if (!rgba) goto cleanup;

    if (aidx >= 0) {
        const AVCodec *adec = avcodec_find_decoder(fmt->streams[aidx]->codecpar->codec_id);
        if (adec) {
            actx = avcodec_alloc_context3(adec);
            if (actx &&
                avcodec_parameters_to_context(actx, fmt->streams[aidx]->codecpar) >= 0 &&
                avcodec_open2(actx, adec, NULL) >= 0) {
                int out_rate = actx->sample_rate > 0 ? actx->sample_rate : 22050;
                AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
                if (swr_alloc_set_opts2(&swr, &out_layout, AV_SAMPLE_FMT_S16, out_rate,
                                        &actx->ch_layout, actx->sample_fmt, out_rate, 0, NULL) == 0 &&
                    swr_init(swr) == 0) {
                    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
                        SDL_InitSubSystem(SDL_INIT_AUDIO);
                    }
                    SDL_AudioSpec want, have;
                    memset(&want, 0, sizeof(want));
                    want.freq = out_rate;
                    want.format = AUDIO_S16LSB;
                    want.channels = 2;
                    want.samples = 1024;
                    adev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
                    if (adev) SDL_PauseAudioDevice(adev, 0);
                }
            }
        }
    }

    win32_audio_set_paused(true);

    /* Flush any stale input events so the click that triggered a level/menu doesn't skip the movie. */
    SDL_Event stale;
    while (SDL_PollEvent(&stale)) {
        if (stale.type == SDL_QUIT) {
            win32_hle_shutdown();
            exit(0);
        }
        if (stale.type == SDL_CONTROLLERDEVICEADDED ||
            stale.type == SDL_CONTROLLERDEVICEREMOVED) {
            recomp_controller_handle_event(&stale);
        }
    }

    double vtb = av_q2d(fmt->streams[vidx]->time_base);
    double fps = av_q2d(fmt->streams[vidx]->avg_frame_rate);
    if (fps <= 0.0 || fps > 120.0) fps = 25.0;
    uint64_t perf_freq = SDL_GetPerformanceFrequency();
    uint64_t start_ticks = SDL_GetPerformanceCounter();
    int64_t vframe_idx = 0;
    bool skipped = false;

    while (!skipped && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == aidx && actx && swr && adev) {
            if (avcodec_send_packet(actx, pkt) >= 0) {
                while (avcodec_receive_frame(actx, frame) >= 0) {
                    int max_out = swr_get_out_samples(swr, frame->nb_samples) + 64;
                    size_t need = (size_t)max_out * 4u; /* stereo S16 */
                    if (need > abuf_cap) {
                        uint8_t *nb = (uint8_t *)realloc(abuf, need);
                        if (!nb) break;
                        abuf = nb;
                        abuf_cap = need;
                    }
                    uint8_t *out_planes[1] = { abuf };
                    int got = swr_convert(swr, out_planes, max_out,
                                          (const uint8_t **)frame->extended_data, frame->nb_samples);
                    if (got > 0) {
                        SDL_QueueAudio(adev, abuf, (Uint32)(got * 4));
                    }
                }
            }
        } else if (pkt->stream_index == vidx) {
            if (avcodec_send_packet(vctx, pkt) >= 0) {
                while (!skipped && avcodec_receive_frame(vctx, frame) >= 0) {
                    if (!sws) {
                        sws = sws_getContext(frame->width, frame->height, (enum AVPixelFormat)frame->format,
                                             dst_w, dst_h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
                        if (!sws) { skipped = true; break; }
                    }
                    uint8_t *dst_planes[4] = { (uint8_t *)rgba, NULL, NULL, NULL };
                    int dst_stride[4] = { dst_w * 4, 0, 0, 0 };
                    sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize,
                              0, frame->height, dst_planes, dst_stride);

                    double target_sec = (frame->best_effort_timestamp != AV_NOPTS_VALUE && vtb > 0.0)
                        ? ((double)frame->best_effort_timestamp * vtb)
                        : ((double)vframe_idx / fps);
                    vframe_idx++;

                    /* Pace to target PTS while remaining responsive to skip inputs */
                    for (;;) {
                        if (poll_movie_skip()) { skipped = true; break; }
                        double elapsed = (perf_freq > 0)
                            ? ((double)(SDL_GetPerformanceCounter() - start_ticks) / (double)perf_freq)
                            : target_sec;
                        double rem = target_sec - elapsed;
                        if (rem <= 0.002) break;
                        SDL_Delay(rem > 0.010 ? 5u : 1u);
                    }
                    if (!skipped) {
                        win32_dx_present_movie_frame((uint32_t)dst_w, (uint32_t)dst_h, rgba);
                    }
                }
            }
        }
        av_packet_unref(pkt);
        if (poll_movie_skip()) skipped = true;
    }

    /* Let remaining buffered audio finish if not skipped */
    if (!skipped && adev) {
        while (SDL_GetQueuedAudioSize(adev) > 0) {
            if (poll_movie_skip()) { skipped = true; break; }
            SDL_Delay(5);
        }
    }

    /* Clear screen to black after movie */
    if (rgba) {
        memset(rgba, 0, (size_t)dst_w * (size_t)dst_h * sizeof(uint32_t));
        win32_dx_present_movie_frame((uint32_t)dst_w, (uint32_t)dst_h, rgba);
    }

    win32_audio_set_paused(false);

cleanup:
    if (adev) {
        SDL_ClearQueuedAudio(adev);
        SDL_CloseAudioDevice(adev);
    }
    if (swr) swr_free(&swr);
    if (sws) sws_freeContext(sws);
    if (actx) avcodec_free_context(&actx);
    if (vctx) avcodec_free_context(&vctx);
    if (frame) av_frame_free(&frame);
    if (pkt) av_packet_free(&pkt);
    free(abuf);
    free(rgba);
    if (fmt) avformat_close_input(&fmt);
}
