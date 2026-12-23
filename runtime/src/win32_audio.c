#include "win32_hle.h"
#include "recomp_log.h"
#include "recomp_overlay.h"

#include <SDL.h>
#include <stdlib.h>
#include <strings.h>

#define QMIX_MAX_WAVES    256
#define QMIX_MAX_CHANNELS 64
#define QMIX_WAVE_BASE    0x000A0000u
#define QMIX_MIX_RATE     22050u
#define QMIX_CHUNK_FRAMES 512u  /* ~23 ms per mix quantum */

typedef struct {
    bool     used;
    uint32_t cb_va;
    uint32_t user_data;
    uint32_t chunk_bytes;
    uint32_t rate;
    uint16_t channels;
    uint16_t bits;
} QMixWave;

typedef struct {
    bool     playing;
    bool     paused;
    bool     eof;
    int32_t  wave_idx;
    uint32_t rate;
    float    volume; /* 0.0 .. 1.0 */
    uint8_t  pcm_buf[16384];
    uint32_t pcm_len;
    uint32_t pcm_pos;
    double   frac_pos;
} QMixChannel;

static SDL_AudioDeviceID g_audio_dev      = 0;
static uint32_t          g_audio_scratch  = 0;
static uint32_t          g_sound_mgr_va   = 0;
static QMixWave          g_waves[QMIX_MAX_WAVES];
static QMixChannel       g_channels[QMIX_MAX_CHANNELS];
static bool              g_audio_pumping  = false;

void win32_audio_set_mgr(uint32_t mgr_va) {
    g_sound_mgr_va = mgr_va;
}

void win32_audio_set_paused(bool paused) {
    if (g_audio_dev) {
        if (paused) SDL_ClearQueuedAudio(g_audio_dev);
        SDL_PauseAudioDevice(g_audio_dev, paused ? 1 : 0);
    }
}

void win32_audio_shutdown(void) {
    if (g_audio_dev) {
        SDL_ClearQueuedAudio(g_audio_dev);
        SDL_CloseAudioDevice(g_audio_dev);
        g_audio_dev = 0;
    }
}

static inline uint32_t stdcall_arg(const CpuState *c, uint32_t idx) {
    return mem_r32(c, c->esp + 4u + idx * 4u);
}

static inline void stdcall_ret(CpuState *c, uint32_t nargs, uint32_t retval) {
    c->eip = cpu_pop32(c);
    c->esp += nargs * 4u;
    c->eax = retval;
}

static bool ensure_sdl_audio(CpuState *c) {
    if (!g_audio_scratch) {
        g_audio_scratch = win32_guest_alloc(c, 32768u, true);
    }
    if (g_audio_dev != 0) return true;
    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            LOG_ERROR("win32-audio", "SDL_InitSubSystem(AUDIO) failed: %s", SDL_GetError());
            return false;
        }
    }
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq     = (int)QMIX_MIX_RATE;
    want.format   = AUDIO_S16LSB;
    want.channels = 2;
    want.samples  = 512;
    want.callback = NULL; /* SDL_QueueAudio mode (thread-safe with single-threaded CpuState) */
    g_audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!g_audio_dev) {
        LOG_ERROR("win32-audio", "SDL_OpenAudioDevice failed: %s", SDL_GetError());
        return false;
    }
    SDL_PauseAudioDevice(g_audio_dev, 0);
    LOG_INFO("win32-audio", "SDL2 Audio opened (%d Hz, %d ch, S16LSB)", have.freq, have.channels);
    return true;
}

static inline void read_pcm_frame(const uint8_t *p, uint32_t src_ch, uint32_t bps,
                                  int32_t *out_l, int32_t *out_r) {
    if (bps == 2) {
        int32_t l = (int16_t)(p[0] | (p[1] << 8));
        *out_l = l;
        *out_r = (src_ch == 2) ? (int16_t)(p[2] | (p[3] << 8)) : l;
    } else {
        int32_t l = ((int32_t)p[0] - 128) * 256;
        *out_l = l;
        *out_r = (src_ch == 2) ? (((int32_t)p[1] - 128) * 256) : l;
    }
}

static inline int16_t soft_clip_s16(int32_t v) {
    /* Linear up to +/-28000, smooth asymptotic knee into +/-32767 to prevent hard-clip crackle. */
    if (v > 28000) {
        int32_t d = v - 28000;
        v = 28000 + (d * 4767) / (d + 4767);
        if (v > 32767) v = 32767;
    } else if (v < -28000) {
        int32_t d = -v - 28000;
        v = -(28000 + (d * 4767) / (d + 4767));
        if (v < -32768) v = -32768;
    }
    return (int16_t)v;
}

static bool channel_refill(CpuState *c, QMixChannel *mc, const QMixWave *w, uint32_t ch) {
    if (mc->eof) {
        mc->playing = false;
        return false;
    }
    uint32_t req = w->chunk_bytes ? w->chunk_bytes : 0x2400u;
    if (req > sizeof(mc->pcm_buf)) req = sizeof(mc->pcm_buf);

    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp, saved_eip = c->eip;

    /* 1. Produce next PCM block (DK2 background thread body 0x00619490, __thiscall) */
    uint32_t has_more = 1;
    if (w->cb_va == 0x006193b0u && w->user_data) {
        c->ecx = w->user_data;
        cpu_push32(c, 0xDEAD0005u);
        recomp_call_indirect(c, 0x00619490u);
        has_more = c->eax;
    }

    /* Zero scratch before callback so an EOF/partial callback never replays stale audio */
    memset(c->mem + g_audio_scratch, 0, req);

    /* 2. Pull PCM block via QMixer callback: BOOL __stdcall cb(lpBuffer, dwBytes, dwUser) */
    cpu_push32(c, w->user_data);
    cpu_push32(c, req);
    cpu_push32(c, g_audio_scratch);
    cpu_push32(c, 0xDEAD0006u);
    recomp_call_indirect(c, w->cb_va);
    uint32_t cb_ret = c->eax;

    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
    c->ebp = saved_ebp; c->eip = saved_eip;

    memcpy(mc->pcm_buf, c->mem + g_audio_scratch, req);
    mc->pcm_len = req;
    mc->pcm_pos = 0;
    if (has_more == 0 || cb_ret == 0) {
        mc->eof = true;
    }

    static uint32_t s_cb_logs = 0;
    if (s_cb_logs < 6) {
        s_cb_logs++;
        int32_t peak = 0;
        for (uint32_t k = 0; k + 1 < req; k += 2) {
            int16_t s = (int16_t)(mc->pcm_buf[k] | (mc->pcm_buf[k + 1] << 8));
            int32_t a = s < 0 ? -s : s;
            if (a > peak) peak = a;
        }
        LOG_TRACE("win32-audio", "Refill ch=%u req=%u has_more=%u cb_ret=%u peak=%d (%uHz %uch %ubit)",
                  ch, req, has_more, cb_ret, peak,
                  mc->rate ? mc->rate : (w->rate ? w->rate : QMIX_MIX_RATE),
               (w->channels == 2) ? 2u : 1u, w->bits);
    }
    return true;
}

void win32_audio_pump(CpuState *c) {
    if (!g_audio_dev || !g_audio_scratch || g_audio_pumping) return;

    /* Pump DK2's sound/speech manager queue (normally thread 0x0060d4a0 -> 0x0060d7c0) */
    if (g_sound_mgr_va && g_sound_mgr_va + 0x58u <= c->mem_size) {
        if (mem_r8(c, g_sound_mgr_va + 0x39u) != 0) {
            g_sound_mgr_va = 0;
        }
    }
    if (g_sound_mgr_va && g_sound_mgr_va + 0x58u <= c->mem_size) {
        uint32_t cnt = mem_r32(c, g_sound_mgr_va + 0x50u);
        uint32_t arr = mem_r32(c, g_sound_mgr_va + 0x44u);
        uint32_t ctx = mem_r32(c, g_sound_mgr_va + 0x54u);
        if (cnt > 0 && cnt <= 64u && arr >= 0x00400000u && arr + cnt * 4u <= c->mem_size && ctx) {
            bool any_q = false;
            for (uint32_t i = 0; i < cnt; i++) {
                if (mem_r32(c, arr + i * 4u) != 0) { any_q = true; break; }
            }
            if (any_q) {
                g_audio_pumping = true;
                uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
                uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
                uint32_t saved_ebp = c->ebp, saved_eip = c->eip;
                uint32_t now_ms = SDL_GetTicks();
                for (uint32_t i = 0; i < cnt; i++) {
                    uint32_t obj = mem_r32(c, arr + i * 4u);
                    if (!obj || obj < 0x00400000u || obj + 4u > c->mem_size) continue;
                    mem_w32(c, arr + i * 4u, 0);
                    uint32_t vt = mem_r32(c, obj);
                    if (vt < 0x00400000u || vt + 0x20u > c->mem_size) continue;
                    uint32_t fn1 = mem_r32(c, vt + 0x1cu);
                    if (fn1 >= 0x00400000u && fn1 < 0x00700000u) {
                        c->ecx = obj;
                        cpu_push32(c, ctx);
                        cpu_push32(c, 0xDEAD0009u);
                        recomp_call_indirect(c, fn1);
                        (void)fpu_pop(c);
                    }
                    vt = mem_r32(c, obj);
                    uint32_t fn2 = (vt >= 0x00400000u && vt + 0x18u <= c->mem_size) ? mem_r32(c, vt + 0x14u) : 0;
                    if (fn2 >= 0x00400000u && fn2 < 0x00700000u) {
                        c->ecx = obj;
                        cpu_push32(c, now_ms);
                        cpu_push32(c, g_audio_scratch + 16384u);
                        cpu_push32(c, 0xDEAD000Au);
                        recomp_call_indirect(c, fn2);
                    }
                }
                c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
                c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
                c->ebp = saved_ebp; c->eip = saved_eip;
                g_audio_pumping = false;
            }
        }
    }

    /* Keep ~160 ms of audio queued (~14 KB at 22050 Hz stereo S16) to absorb frame spikes */
    uint32_t target_bytes = (QMIX_MIX_RATE * 4u * 16u) / 100u;
    if (SDL_GetQueuedAudioSize(g_audio_dev) >= target_bytes) return;

    g_audio_pumping = true;
    int32_t mix_l[QMIX_CHUNK_FRAMES];
    int32_t mix_r[QMIX_CHUNK_FRAMES];
    int16_t out_s16[QMIX_CHUNK_FRAMES * 2u];

    for (int iter = 0; iter < 8 && SDL_GetQueuedAudioSize(g_audio_dev) < target_bytes; iter++) {
        memset(mix_l, 0, sizeof(mix_l));
        memset(mix_r, 0, sizeof(mix_r));
        bool any_active = false;

        for (uint32_t ch = 0; ch < QMIX_MAX_CHANNELS; ch++) {
            QMixChannel *mc = &g_channels[ch];
            if (!mc->playing || mc->paused) continue;
            if (mc->wave_idx < 0 || mc->wave_idx >= QMIX_MAX_WAVES) {
                mc->playing = false;
                continue;
            }
            QMixWave *w = &g_waves[mc->wave_idx];
            if (!w->used || !w->cb_va) {
                mc->playing = false;
                continue;
            }
            uint32_t src_rate = mc->rate ? mc->rate : (w->rate ? w->rate : QMIX_MIX_RATE);
            uint32_t src_ch   = (w->channels == 2) ? 2u : 1u;
            uint32_t bps      = (w->bits == 8) ? 1u : 2u;
            uint32_t frame_sz = src_ch * bps;
            double   step     = (double)src_rate / (double)QMIX_MIX_RATE;
            float    vol      = mc->volume;

            for (uint32_t f = 0; f < QMIX_CHUNK_FRAMES; f++) {
                /* Seamlessly refill mid-chunk so non-512-aligned PCM blocks never leave silence gaps */
                if (mc->pcm_pos + frame_sz > mc->pcm_len) {
                    if (!channel_refill(c, mc, w, ch)) break;
                    if (mc->pcm_pos + frame_sz > mc->pcm_len) {
                        mc->playing = false;
                        break;
                    }
                }
                any_active = true;

                int32_t l0 = 0, r0 = 0;
                read_pcm_frame(mc->pcm_buf + mc->pcm_pos, src_ch, bps, &l0, &r0);

                int32_t sl = l0, sr = r0;
                if (src_rate != QMIX_MIX_RATE && mc->pcm_pos + 2u * frame_sz <= mc->pcm_len) {
                    int32_t l1 = 0, r1 = 0;
                    read_pcm_frame(mc->pcm_buf + mc->pcm_pos + frame_sz, src_ch, bps, &l1, &r1);
                    double frac = mc->frac_pos;
                    sl = l0 + (int32_t)((l1 - l0) * frac);
                    sr = r0 + (int32_t)((r1 - r0) * frac);
                }

                mix_l[f] += (int32_t)(sl * vol);
                mix_r[f] += (int32_t)(sr * vol);

                mc->frac_pos += step;
                uint32_t adv = (uint32_t)mc->frac_pos;
                if (adv > 0) {
                    mc->frac_pos -= (double)adv;
                    mc->pcm_pos += adv * frame_sz;
                }
            }
        }

        if (!any_active) break;

        if (g_recomp_cfg.mute_audio || g_recomp_cfg.master_volume <= 0.001f) {
            memset(out_s16, 0, sizeof(out_s16));
        } else {
            float mvol = g_recomp_cfg.master_volume;
            for (uint32_t f = 0; f < QMIX_CHUNK_FRAMES; f++) {
                int32_t l = (int32_t)(mix_l[f] * mvol);
                int32_t r = (int32_t)(mix_r[f] * mvol);
                out_s16[f * 2u + 0u] = soft_clip_s16(l);
                out_s16[f * 2u + 1u] = soft_clip_s16(r);
            }
        }
        SDL_QueueAudio(g_audio_dev, out_s16, sizeof(out_s16));
        static uint32_t s_audio_chunks = 0;
        s_audio_chunks++;
        if (s_audio_chunks == 1 || (s_audio_chunks % 50) == 0) {
            LOG_TRACE("win32-audio", "Streamed %u PCM chunks (%u bytes queued)",
                      s_audio_chunks, SDL_GetQueuedAudioSize(g_audio_dev));
        }
    }
    g_audio_pumping = false;
}

bool win32_dispatch_audio(CpuState *c, const char *dll, const char *name) {
    if (strcasecmp(dll, "QMIXER.dll") != 0) return false;

    if (strcmp(name, "QSWaveMixInitEx") == 0) {
        const char *no_audio = getenv("DK2_NO_AUDIO");
        if (no_audio && *no_audio && atoi(no_audio) != 0) {
            stdcall_ret(c, 1, 0);
            return true;
        }
        bool ok = ensure_sdl_audio(c);
        memset(g_waves, 0, sizeof(g_waves));
        for (uint32_t i = 0; i < QMIX_MAX_CHANNELS; i++) {
            g_channels[i].playing = false;
            g_channels[i].paused = false;
            g_channels[i].wave_idx = -1;
            g_channels[i].rate = QMIX_MIX_RATE;
            g_channels[i].volume = 1.0f;
        }
        stdcall_ret(c, 1, ok ? 0x00090001u : 0u);
        return true;
    }
    if (strcmp(name, "QSWaveMixCloseSession") == 0) {
        if (g_audio_dev) {
            SDL_CloseAudioDevice(g_audio_dev);
            g_audio_dev = 0;
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixActivate") == 0) {
        if (g_audio_dev) SDL_PauseAudioDevice(g_audio_dev, stdcall_arg(c, 1) ? 0 : 1);
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixOpenChannel") == 0 ||
        strcmp(name, "QSWaveMixSetOptions") == 0 ||
        strcmp(name, "QSWaveMixSetListenerPosition") == 0 ||
        strcmp(name, "QSWaveMixSetListenerVelocity") == 0 ||
        strcmp(name, "QSWaveMixSetSpeedOfSound") == 0) {
        stdcall_ret(c, 3, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixSetSpeakerPlacement") == 0) {
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixOpenWaveEx") == 0) {
        uint32_t qswave_va = stdcall_arg(c, 1);
        uint32_t handle = 0;
        if (qswave_va && (uint64_t)qswave_va + 20 <= c->mem_size) {
            uint32_t wfx_va = mem_r32(c, qswave_va + 0);
            uint32_t chunk  = mem_r32(c, qswave_va + 4);
            uint32_t cb_va  = mem_r32(c, qswave_va + 8);
            uint32_t user   = mem_r32(c, qswave_va + 12);
            if (chunk == 0 || chunk > 16384u) chunk = 0x2400u;
            uint16_t ch     = (wfx_va && wfx_va + 16 <= c->mem_size) ? mem_r16(c, wfx_va + 2) : 1;
            uint32_t rate   = (wfx_va && wfx_va + 16 <= c->mem_size) ? mem_r32(c, wfx_va + 4) : QMIX_MIX_RATE;
            uint16_t bits   = (wfx_va && wfx_va + 16 <= c->mem_size) ? mem_r16(c, wfx_va + 14) : 16;
            if (ch == 0 || ch > 2) ch = 2;
            if (rate < 8000 || rate > 48000) rate = QMIX_MIX_RATE;
            if (bits != 8 && bits != 16) bits = 16;
            for (uint32_t i = 0; i < QMIX_MAX_WAVES; i++) {
                if (!g_waves[i].used) {
                    g_waves[i].used        = true;
                    g_waves[i].cb_va       = cb_va;
                    g_waves[i].user_data   = user;
                    g_waves[i].chunk_bytes = chunk;
                    g_waves[i].rate        = rate ? rate : QMIX_MIX_RATE;
                    g_waves[i].channels    = ch ? ch : 1;
                    g_waves[i].bits        = bits ? bits : 16;
                    handle = QMIX_WAVE_BASE + i;
                    static uint32_t s_open_logs = 0;
                    if (s_open_logs < 25) {
                        s_open_logs++;
                        LOG_DEBUG("win32-audio", "OpenWaveEx #%u -> 0x%08x (flags=0x%x cb=0x%08x user=0x%08x %uHz %uch %ubit)",
                                  s_open_logs, handle, stdcall_arg(c, 2), cb_va, user, g_waves[i].rate, g_waves[i].channels, g_waves[i].bits);
                    }
                    break;
                }
            }
        }
        stdcall_ret(c, 3, handle);
        return true;
    }
    if (strcmp(name, "QSWaveMixFreeWave") == 0) {
        uint32_t hwave = stdcall_arg(c, 1);
        if (hwave >= QMIX_WAVE_BASE && hwave < QMIX_WAVE_BASE + QMIX_MAX_WAVES) {
            uint32_t idx = hwave - QMIX_WAVE_BASE;
            for (uint32_t ch = 0; ch < QMIX_MAX_CHANNELS; ch++) {
                if (g_channels[ch].wave_idx == (int32_t)idx) {
                    g_channels[ch].playing = false;
                    g_channels[ch].wave_idx = -1;
                }
            }
            g_waves[idx].used = false;
        }
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixPlayEx") == 0) {
        uint32_t ch    = stdcall_arg(c, 1);
        uint32_t hwave = stdcall_arg(c, 3);
        if (ch < QMIX_MAX_CHANNELS && hwave >= QMIX_WAVE_BASE && hwave < QMIX_WAVE_BASE + QMIX_MAX_WAVES) {
            uint32_t idx = hwave - QMIX_WAVE_BASE;
            /* Ensure newly started channels aren't left muted from init-time SetVolume(0) */
            if (g_channels[ch].volume <= 0.001f) g_channels[ch].volume = 0.85f;
            g_channels[ch].wave_idx = (int32_t)idx;
            g_channels[ch].rate     = g_waves[idx].rate;
            g_channels[ch].playing  = true;
            g_channels[ch].paused   = false;
            g_channels[ch].eof      = false;
            g_channels[ch].pcm_len  = 0;
            g_channels[ch].pcm_pos  = 0;
            g_channels[ch].frac_pos = 0.0;
            static uint32_t s_play_logs = 0;
            if (s_play_logs < 25) {
                s_play_logs++;
                LOG_DEBUG("win32-audio", "PlayEx #%u(ch=%u, flags=0x%x, wave=0x%08x, loops=%u)",
                          s_play_logs, ch, stdcall_arg(c, 2), hwave, stdcall_arg(c, 4));
            }
        }
        stdcall_ret(c, 6, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixStopChannel") == 0) {
        uint32_t ch    = stdcall_arg(c, 1);
        uint32_t flags = stdcall_arg(c, 2);
        if (flags & 1u) {
            for (uint32_t i = 0; i < QMIX_MAX_CHANNELS; i++) g_channels[i].playing = false;
        } else if (ch < QMIX_MAX_CHANNELS) {
            g_channels[ch].playing = false;
        }
        stdcall_ret(c, 3, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixPauseChannel") == 0) {
        uint32_t ch    = stdcall_arg(c, 1);
        uint32_t flags = stdcall_arg(c, 2);
        if (flags & 1u) {
            for (uint32_t i = 0; i < QMIX_MAX_CHANNELS; i++) g_channels[i].paused = true;
        } else if (ch < QMIX_MAX_CHANNELS) {
            g_channels[ch].paused = true;
        }
        stdcall_ret(c, 3, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixRestartChannel") == 0) {
        uint32_t ch    = stdcall_arg(c, 1);
        uint32_t flags = stdcall_arg(c, 2);
        if (flags & 1u) {
            for (uint32_t i = 0; i < QMIX_MAX_CHANNELS; i++) g_channels[i].paused = false;
        } else if (ch < QMIX_MAX_CHANNELS) {
            g_channels[ch].paused = false;
        }
        stdcall_ret(c, 3, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixSetVolume") == 0) {
        uint32_t ch    = stdcall_arg(c, 1);
        uint32_t flags = stdcall_arg(c, 2);
        uint32_t vol   = stdcall_arg(c, 3);
        float v = (float)vol / 32767.0f;
        if (v > 1.0f) v = 1.0f;
        if (flags & 1u) {
            for (uint32_t i = 0; i < QMIX_MAX_CHANNELS; i++) g_channels[i].volume = v;
        } else if (ch < QMIX_MAX_CHANNELS) {
            g_channels[ch].volume = v;
        }
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixSetFrequency") == 0) {
        uint32_t ch   = stdcall_arg(c, 1);
        uint32_t freq = stdcall_arg(c, 3);
        if (ch < QMIX_MAX_CHANNELS && freq >= 4000 && freq <= 96000) {
            g_channels[ch].rate = freq;
        }
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixEnableChannel") == 0 ||
        strcmp(name, "QSWaveMixSetPanRate") == 0 ||
        strcmp(name, "QSWaveMixSetPosition") == 0 ||
        strcmp(name, "QSWaveMixSetSourcePosition") == 0 ||
        strcmp(name, "QSWaveMixSetDistanceMapping") == 0 ||
        strcmp(name, "QSWaveMixSetListenerOrientation") == 0) {
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixConfigureChannel") == 0 ||
        strcmp(name, "QSWaveMixSetSourceCone") == 0) {
        stdcall_ret(c, 5, 0);
        return true;
    }
    if (strcmp(name, "QSWaveMixGetDirectSound") == 0) {
        uint32_t out = stdcall_arg(c, 1);
        if (out) mem_w32(c, out, 0);
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "QSWaveMixGetDirectSoundBuffer") == 0) {
        uint32_t out = stdcall_arg(c, 2);
        if (out) mem_w32(c, out, 0);
        stdcall_ret(c, 3, 1);
        return true;
    }

    LOG_WARN("win32-audio", "Unhandled %s!%s", dll, name);
    stdcall_ret(c, 0, 0);
    return true;
}
