/*
 * Copyright (c) 2019-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License version
 * 2.1 and only version 2.1 as published by the Free Software Foundation
 *
 * This library is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301  USA
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <math.h>

#include <pulse/rtclock.h>
#include <pulse/timeval.h>
#include <pulse/util.h>
#include <pulsecore/core-rtclock.h>
#include <pulsecore/core-format.h>
#include <pulsecore/modargs.h>
#include <pulsecore/thread.h>
#include <pulsecore/thread-mq.h>
#include <pulsecore/rtpoll.h>
#include <pulsecore/sink.h>
#include <pulsecore/memchunk.h>
#include <pulsecore/mutex.h>
#include <pulsecore/core-util.h>

#include <sys/time.h>
#include <time.h>

#include "qal-sink.h"
#include "qal-utils.h"
#include "qal-jack-format.h"

/* #define SINK_DEBUG */

/* #define SINK_DUMP_ENABLED */

#define PAL_MAX_GAIN 1

#define PA_ALTERNATE_SINK_RATE 44100
#define PA_FORMAT_DEFAULT_SAMPLE_RATE_INDEX 0
#define PA_FORMAT_DEFAULT_SAMPLE_FORMAT_INDEX 0
#define PA_DEFAULT_SINK_FORMAT PA_SAMPLE_S16LE
#define PA_DEFAULT_SINK_RATE 48000
#define PA_DEFAULT_SINK_CHANNELS 2
#define PA_BITS_PER_BYTE 8
#define PA_DEFAULT_BUFFER_DURATION_MS 25
#define PA_LOW_LATENCY_BUFFER_DURATION_MS 5
#define PA_DEEP_BUFFER_BUFFER_DURATION_MS 20
#define PA_DEVICE_OUT_USB_HEADSET_BUFFER_SIZE 192
#define PA_PAL_SINK_TARGET_CLOSED 0
#define PA_PAL_SINK_TARGET_OPEN   1
#define PA_PAL_SINK_TS_REFRESH_USEC (100 * PA_USEC_PER_MSEC)

typedef struct {
    uint32_t gen;
    int rc;
    uint64_t latency_us;
    bool ts_valid;
    uint64_t ts_session_time;
} pal_sink_write_done;

typedef struct {
    struct pa_idxset *sinks;
} pa_pal_sink_module_data;

/* Like pa_pal_sink_start(), but never frees pal_sdata on failure: the IO thread
 * and main thread still reference it. Runs on the worker thread only. */
typedef struct pal_sink_start_failed_msg {
    pa_sink *sink;
    uint32_t gen;
} pal_sink_start_failed_msg;

static pa_pal_sink_module_data *mdata = NULL;

static int restart_pal_sink(pa_sink *s, pa_encoding_t encoding, pa_sample_spec *ss, pa_channel_map *map,
                            pa_pal_card_port_device_data *port_device_data, pal_stream_type_t type, int sink_id,
                            pa_pal_sink_data *sdata, uint32_t buffer_size, uint32_t buffer_count, bool start_stream);
static int create_pal_sink(pa_pal_sink_config *sink, pa_pal_card_port_device_data *port_device_data, pa_pal_sink_data *sdata);
static int close_pal_sink(pa_pal_sink_data *sdata);
static int free_pa_sink(pa_pal_sink_data *sdata);
static int open_pal_sink(pa_pal_sink_data *sdata);
static int pa_pal_set_param(pal_sink_data *pal_sdata, uint32_t param_id);

static const uint32_t supported_sink_rates[] =
                          {8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000};

static size_t sink_get_buffer_size(pa_sample_spec spec, pal_stream_type_t type) {
    uint32_t buffer_duration = PA_DEFAULT_BUFFER_DURATION_MS;
    size_t length = 0;

    switch (type) {
        case PAL_STREAM_DEEP_BUFFER:
            buffer_duration = PA_DEEP_BUFFER_BUFFER_DURATION_MS;
            break;
        case PAL_STREAM_LOW_LATENCY:
            buffer_duration = PA_LOW_LATENCY_BUFFER_DURATION_MS;
            break;
        default:
            break;
    }
    length = ((spec.rate * buffer_duration * spec.channels * pa_sample_size_of_format(spec.format)) / 1000);

    return pa_frame_align(length, &spec);
}

static pa_sample_format_t pa_pal_sink_find_nearest_supported_pa_format(pa_sample_format_t format) {
    pa_sample_format_t format1;

    switch(format) {
        case PA_SAMPLE_S16LE:
        case PA_SAMPLE_U8:
        case PA_SAMPLE_ALAW:
        case PA_SAMPLE_S16BE:
            format1 = PA_SAMPLE_S16LE;
            break;
        case PA_SAMPLE_S24LE:
        case PA_SAMPLE_S24BE:
        case PA_SAMPLE_S24_32LE:
        case PA_SAMPLE_S24_32BE:
            format1 = PA_SAMPLE_S24LE;
            break;
        case PA_SAMPLE_S32LE:
        case PA_SAMPLE_FLOAT32LE:
        case PA_SAMPLE_S32BE:
            format1 = PA_SAMPLE_S32LE;
            break;
        default:
            format1 = PA_SAMPLE_S16LE;
            pa_log_error(" unsupport format %d hence defaulting to %d",format, format1);
    }
    return format1;

}

static uint32_t pa_pal_sink_find_nearest_supported_sample_rate(uint32_t sample_rate) {
    uint32_t i;
    uint32_t nearest_rate = PA_DEFAULT_SINK_RATE;

    for (i = 0; i < ARRAY_SIZE(supported_sink_rates) ; i++) {
        if (sample_rate == supported_sink_rates[i]) {
            nearest_rate = sample_rate;
            break;
        } else if (sample_rate > supported_sink_rates[i]) {
            nearest_rate = supported_sink_rates[i];
        }
    }

    return nearest_rate;
}

static const char *pa_pal_sink_get_name_from_type(pal_stream_type_t type) {
    const char *name = NULL;

    if (type == PAL_STREAM_LOW_LATENCY)
        name = "low_latency";
    else if (type == PAL_STREAM_DEEP_BUFFER)
        name = "deep_buffer";
    else if (type == PAL_STREAM_COMPRESSED)
        name = "offload";
    else if (type == PAL_STREAM_VOIP_TX)
        name = "voip_tx";
    else if (type == PAL_STREAM_VOIP_RX)
        name = "voip_rx";
    else if (type == PAL_STREAM_GENERIC)
        name = "direct_pcm";
    else if (type == PAL_STREAM_PCM_OFFLOAD)
        name = "pcm_offload";

    return name;
}

static void pa_pal_sink_set_volume_cb(pa_sink *s) {
    pa_pal_sink_data *sdata = NULL;
    float gain;
    int rc;
    pa_volume_t volume;
    pal_sink_data *pal_sdata = NULL;
    struct pal_volume_data *volume_data = NULL;
    uint32_t i,no_vol_pair;
    uint32_t channel_mask = 1;

    pa_assert(s);
    sdata = (pa_pal_sink_data *)s->userdata;

    if (!PA_SINK_IS_RUNNING(s->state)) {
        pa_log_error("set volume is supported only when sink is in RUNNING state\n");
        return;
    }
    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);
    pa_assert(sdata->pal_sdata->stream_handle);

    pal_sdata = sdata->pal_sdata;
    no_vol_pair = pal_sdata->stream_attributes->out_media_config.ch_info.channels;

    gain = ((float) pa_cvolume_max(&s->real_volume) * (float)PAL_MAX_GAIN) / (float)PA_VOLUME_NORM;
    volume = (pa_volume_t) roundf((float) gain * PA_VOLUME_NORM / PAL_MAX_GAIN);

    volume_data = (struct pal_volume_data *)malloc(sizeof(uint32_t) +
                                                 (sizeof(struct pal_channel_vol_kv) * (no_vol_pair)));
    if (!volume_data) {
        pa_log_error("malloc failed for size %zu", sizeof(uint32_t) +
                 (sizeof(struct pal_channel_vol_kv) * (no_vol_pair)));
        return;
    }

    volume_data->no_of_volpair = no_vol_pair;

    for (i = 0; i < no_vol_pair; i++) {
        channel_mask = (channel_mask | pal_sdata->stream_attributes->out_media_config.ch_info.ch_map[i]);
    }

    channel_mask = (channel_mask << 1);

    for (i = 0; i < no_vol_pair; i++) {
        volume_data->volume_pair[i].channel_mask = channel_mask;
        volume_data->volume_pair[i].vol = gain;
    }

    pa_mutex_lock(pal_sdata->mutex);
    rc = pal_stream_set_volume(pal_sdata->stream_handle, volume_data);
    pa_mutex_unlock(pal_sdata->mutex);
    if (rc)
        pa_log_error("pal stream : unable to set volume error %d\n", rc);
    else
        pa_cvolume_set(&s->real_volume, s->real_volume.channels, volume); /* TODO: Is this correct?  */

    pa_xfree(volume_data);
    return;
}

static int pa_pal_sink_fill_info(pa_pal_sink_config *sink, pal_sink_data *pal_sdata, pa_pal_card_port_device_data *port_device_data, pal_audio_fmt_t encoding) {
    pa_assert(pal_sdata);

    pal_sdata->stream_attributes = pa_xnew0(struct pal_stream_attributes, 1);
    pal_sdata->stream_attributes->type = sink->stream_type;
    pal_sdata->stream_attributes->info.opt_stream_info.version = 1;
    pal_sdata->stream_attributes->info.opt_stream_info.duration_us = -1;
    pal_sdata->stream_attributes->info.opt_stream_info.has_video = false;
    pal_sdata->stream_attributes->info.opt_stream_info.is_streaming = false;

    pal_sdata->stream_attributes->flags = 0;
    pal_sdata->stream_attributes->direction = PAL_AUDIO_OUTPUT;
    pal_sdata->stream_attributes->out_media_config.sample_rate = sink->default_spec.rate;
    pal_sdata->stream_attributes->out_media_config.bit_width = pa_sample_size_of_format(sink->default_spec.format) * PA_BITS_PER_BYTE;

    switch (pal_sdata->stream_attributes->out_media_config.bit_width) {
        case 32:
            pal_sdata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S32_LE;
            break;
        case 24:
            pal_sdata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_PCM_S24_3LE;
            break;
        default:
            pal_sdata->stream_attributes->out_media_config.aud_fmt_id = PAL_AUDIO_FMT_DEFAULT_PCM;
            break;
    }

    pal_sdata->compressed = (encoding != PAL_AUDIO_FMT_PCM_S16_LE ? true : false);
    if (pal_sdata->stream_attributes->type == PAL_STREAM_COMPRESSED) {
        pal_sdata->stream_attributes->info.opt_stream_info.duration_us = 4000;
        pal_sdata->stream_attributes->flags = PAL_STREAM_FLAG_NON_BLOCKING_MASK;
        pal_sdata->compressed = true;
    }

    pal_sdata->pal_snd_dec = pa_xnew0(pal_snd_dec_t, 1);
    memset(pal_sdata->pal_snd_dec, 0, sizeof(pal_snd_dec_t));

    if (!pa_pal_channel_map_to_pal(&sink->default_map, &pal_sdata->stream_attributes->out_media_config.ch_info)) {
        pa_log_error("%s: unsupported channel map", __func__);
        pa_xfree(&pal_sdata->stream_attributes->out_media_config.ch_info);
        return -1;
    }

    pal_sdata->pal_device = pa_xnew0(struct pal_device, 1);
    memset(pal_sdata->pal_device, 0, sizeof(struct pal_device));
    pal_sdata->pal_device->id = port_device_data->device;
    pal_sdata->pal_device->config.sample_rate = port_device_data->default_spec.rate;
    pal_sdata->pal_device->config.bit_width = 16;
    if (sink->pal_devicepp_config) {
        pa_strlcpy(pal_sdata->pal_device->custom_config.custom_key, sink->pal_devicepp_config, sizeof(pal_sdata->pal_device->custom_config.custom_key));
    }
    if (!pa_pal_channel_map_to_pal(&port_device_data->default_map, &pal_sdata->pal_device->config.ch_info)) {
        pa_log_error("%s: unsupported channel map", __func__);
        pa_xfree(&pal_sdata->pal_device->config.ch_info);
        return -1;
    }

    pal_sdata->device_url = NULL; /* TODO: useful for BT devices */
    pal_sdata->bytes_written = 0;
    pal_sdata->index = sink->id;
    pal_sdata->buffer_size = (size_t)(sink->buffer_size);
    pal_sdata->buffer_count = (size_t)(sink->buffer_count);
    /* FIXME: Add DSP latency */
    pal_sdata->sink_latency_us = pa_bytes_to_usec(pal_sdata->buffer_size, &sink->default_spec);
    pa_log_debug("sink latency %dus", pal_sdata->sink_latency_us);

    pal_sdata->standby = true;

    return 0;
}

static uint64_t pa_pal_sink_latency_from_snapshot(const pa_sample_spec *ss, uint64_t bytes_written,
                                                  uint64_t abs_qtimer_time_stamp, uint64_t session_time_stamp) {
    uint64_t bytes_rendered, cur_qtimer, cur_session_time;
    int64_t ticks = 0;

#if defined __aarch64__
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
#else
    asm volatile("mrrc p15, 1, %Q0, %R0, c14" : "=r"(ticks));
#endif
    cur_qtimer = (uint64_t)(ticks * 10/192);

    if (abs_qtimer_time_stamp > cur_qtimer) {
        uint64_t time_in_future = abs_qtimer_time_stamp - cur_qtimer;
        if (time_in_future >= session_time_stamp)
            return 0;
        cur_session_time = session_time_stamp - time_in_future;
    } else {
        cur_session_time = session_time_stamp + (cur_qtimer - abs_qtimer_time_stamp);
    }

    bytes_rendered = pa_usec_to_bytes(cur_session_time, ss);
    if (bytes_written <= bytes_rendered)
        return 0;

    return pa_bytes_to_usec(bytes_written - bytes_rendered, ss);
}

static uint64_t pa_pal_sink_get_latency(pa_pal_sink_data *sdata) {
    int rc;
    uint64_t bytes_rendered;
    int64_t delta, latency = 0, ticks = 0;
    uint64_t cur_qtimer, abs_qtimer_time_stamp, session_time_stamp;
    uint64_t cur_session_time = 0, time_in_future = 0, time_elapsed = 0;
    pal_sink_data *pal_sdata;
    pa_sink_data *pa_sdata;
    struct pal_session_time stime = {0};

#ifdef SINK_DEBUG
    pa_log_debug("%s", __func__);
#endif

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pal_sdata);

    pal_sdata = sdata->pal_sdata;
    pa_sdata = sdata->pa_sdata;

    pa_assert(pa_sdata->sink);

    /* The worker may be inside pal_stream_start (or hold no handle yet);
     * querying PAL here would block the IO thread and, through it, the main loop. */
    if (pal_sdata->async_start && !pal_sdata->ready)
        return 0;

    if (pal_sdata->async_write) {
        if (pal_sdata->io_ts_valid)
            pa_sdata->sink->sess_time = pal_sdata->io_ts_session_time;
        return pal_sdata->io_latency_us;
    }

    pa_assert(sdata->pal_sdata->stream_handle);

    rc = pal_get_timestamp(sdata->pal_sdata->stream_handle, &stime);
    if (!rc) {
        abs_qtimer_time_stamp = (uint64_t)(((uint64_t)stime.absolute_time.value_msw << 32) | (uint64_t)stime.absolute_time.value_lsw);
        session_time_stamp = (uint64_t)(((uint64_t)stime.session_time.value_msw << 32) | (uint64_t)stime.session_time.value_lsw);
        pa_sdata->sink->sess_time = session_time_stamp;

#ifdef SINK_DEBUG
        pa_log_debug("%s: abs_qtimer_time_stamp %" PRId64 " us, session_time_stamp %" PRId64 " us", __func__,
                     abs_qtimer_time_stamp, session_time_stamp);
#endif

#if defined __aarch64__
        asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
#else
        asm volatile("mrrc p15, 1, %Q0, %R0, c14" : "=r"(ticks));
#endif

        cur_qtimer = (uint64_t)(ticks * 10/192);

#ifdef SINK_DEBUG
        pa_log_debug("%s:: ticks %" PRId64 " us, qtimer %" PRId64 " us", __func__, ticks, (int64_t)cur_qtimer);
#endif

        if (abs_qtimer_time_stamp > cur_qtimer) {
            time_in_future = abs_qtimer_time_stamp - cur_qtimer;
            if (time_in_future < session_time_stamp) {
                cur_session_time = session_time_stamp - time_in_future;
                bytes_rendered = pa_usec_to_bytes(cur_session_time, &pa_sdata->sink->sample_spec);
            } else {
                bytes_rendered = 0;
            }
        } else {
            time_elapsed = cur_qtimer - abs_qtimer_time_stamp;
            cur_session_time = session_time_stamp + time_elapsed;
            bytes_rendered = pa_usec_to_bytes(cur_session_time, &pa_sdata->sink->sample_spec);
        }

        delta = pal_sdata->bytes_written - bytes_rendered;
        /* bytes written should never be less than bytes rendered */
        if (delta <= 0) {
#ifdef SINK_DEBUG
            pa_log_debug("latency is 0");
#endif
            return 0;
        }

        latency = pa_bytes_to_usec(delta, &pa_sdata->sink->sample_spec);
#ifdef SINK_DEBUG
        pa_log_debug("%s:: time_in_future %" PRId64 ", cur_session_time %" PRId64 " bytes_rendered %d, latency %" PRId64 "", __func__,
                     time_in_future, cur_session_time, bytes_rendered, (int64_t)latency);
#endif
    } else  {
        latency = (int64_t)(pa_bytes_to_usec(pal_sdata->bytes_written, &pa_sdata->sink->sample_spec));
#ifdef SINK_DEBUG
        pa_log_debug("pal_get_timestamp failed, using latency based on written bytes latency = %" PRId64 "", latency);
#endif
    }

    if (latency < 0) {
        pa_log_error("latency is invalid (-ve), resetting it zero");
        latency = 0;
    }

    return (uint64_t)latency;
}

static int pa_pal_sink_start(pa_pal_sink_data *sdata) {
    int rc = 0;
    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);
    pal_sink_data *pal_sdata = sdata->pal_sdata;
    pa_log_debug("%s %d", __func__, pal_sdata->standby);

    if (pal_sdata->standby) {
        if (!sdata->pal_sink_opened) {
            rc = open_pal_sink(sdata);
            if (rc) {
                pa_log_error("pal sink open failed, error %d", rc);
                return rc;
            }
        }

        if (pal_sdata->compressed) {
             rc = pa_pal_set_param(pal_sdata, PAL_PARAM_ID_CODEC_CONFIGURATION);
             if (rc) {
                pa_log_error("pa_pal_set_param failed, error %d\n", rc);
                goto cleanup;
            }
        }

        rc = pal_stream_start(pal_sdata->stream_handle);
        if (rc) {
            pa_log_error("pal_stream_start failed, error %d\n", rc);
            goto cleanup;
        }
    } else {
        pa_log_debug("pal_stream already started");
    }

    pal_sdata->standby = false;

    return 0;

cleanup:
    if (close_pal_sink(sdata))
        pa_log_error("could not close sink handle %p", sdata->pal_sdata->stream_handle);
    return rc;
}

static int pa_pal_sink_standby(pa_pal_sink_data *sdata) {
    int rc = 0;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);

    pa_log_debug("%s",__func__);

    if (sdata->pal_sink_opened) {
        rc = close_pal_sink(sdata);
        if (PA_UNLIKELY(rc))
            pa_log_error("could not close sink handle %p, error %d", sdata->pal_sdata->stream_handle, rc);
    } else {
        pa_log_debug("pal_stream already in standby");
    }

    return 0;
}

static int pa_pal_sink_worker_refresh_timestamp(pal_sink_data *pal_sdata) {
    struct pal_session_time stime = {0};
    int rc;

    rc = pal_get_timestamp(pal_sdata->stream_handle, &stime);
    if (rc) {
        pal_sdata->ts_valid = false;
        return rc;
    }

    pal_sdata->ts_abs_qtimer = (uint64_t)(((uint64_t)stime.absolute_time.value_msw << 32) | (uint64_t)stime.absolute_time.value_lsw);
    pal_sdata->ts_session_time = (uint64_t)(((uint64_t)stime.session_time.value_msw << 32) | (uint64_t)stime.session_time.value_lsw);
    pal_sdata->ts_taken = pa_rtclock_now();
    pal_sdata->ts_valid = pal_sdata->ts_session_time != 0 && pal_sdata->ts_abs_qtimer != 0;

    return pal_sdata->ts_valid ? 0 : -1;
}

static void pa_pal_sink_worker_write(pa_pal_sink_data *sdata, uint32_t gen, pa_memchunk *chunk) {
    pal_sink_data *pal_sdata = sdata->pal_sdata;
    pal_sink_write_done *done = pa_xnew0(pal_sink_write_done, 1);
    pa_sample_spec ss = pal_sdata->worker_sample_spec;
    bool current;
    int rc = -1;

    pa_mutex_lock(pal_sdata->worker_mutex);
    current = (gen == pal_sdata->worker_applied_gen && pal_sdata->worker_target == PA_PAL_SINK_TARGET_OPEN);
    pa_mutex_unlock(pal_sdata->worker_mutex);

    if (current && !pal_sdata->standby && chunk->memblock) {
        struct pal_buffer out_buf;
        void *data;

        memset(&out_buf, 0, sizeof(struct pal_buffer));
        data = pa_memblock_acquire(chunk->memblock);
        out_buf.buffer = (uint8_t *)data + chunk->index;
        out_buf.size = chunk->length;

        pa_mutex_lock(pal_sdata->mutex);
        if (pal_sdata->stream_handle)
            rc = pal_stream_write(pal_sdata->stream_handle, &out_buf);
        pa_mutex_unlock(pal_sdata->mutex);

        pa_memblock_release(chunk->memblock);

        if (rc) {
            pa_log_error("Could not write data: %d", rc);
        } else {
            pal_sdata->bytes_written += out_buf.size;
            if (pal_sdata->stream_handle &&
                (!pal_sdata->ts_valid || pa_rtclock_now() - pal_sdata->ts_taken >= PA_PAL_SINK_TS_REFRESH_USEC))
                pa_pal_sink_worker_refresh_timestamp(pal_sdata);
        }
    }

    done->gen = gen;
    done->rc = rc;
    if (pal_sdata->ts_valid)
        done->latency_us = pa_pal_sink_latency_from_snapshot(&ss, pal_sdata->bytes_written,
                                                             pal_sdata->ts_abs_qtimer, pal_sdata->ts_session_time);
    else
        done->latency_us = pa_bytes_to_usec(pal_sdata->bytes_written, &ss);
    done->ts_valid = pal_sdata->ts_valid;
    done->ts_session_time = pal_sdata->ts_session_time;

    pa_asyncmsgq_post(sdata->pa_sdata->thread_mq.inq, PA_MSGOBJECT(sdata->pa_sdata->sink),
                      PA_QAL_SINK_MESSAGE_WRITE_DONE, done, 0, NULL, pa_xfree);
}

static void pa_pal_sink_start_failed_msg_free(void *p) {
    pal_sink_start_failed_msg *msg = p;

    if (!msg)
        return;

    if (msg->sink)
        pa_sink_unref(msg->sink);
    pa_xfree(msg);
}

static int pa_pal_sink_worker_open_and_start(pa_pal_sink_data *sdata) {
    pal_sink_data *pal_sdata = sdata->pal_sdata;
    int rc = 0;

    if (!pal_sdata->standby)
        return 0;

    if (!sdata->pal_sink_opened) {
        rc = open_pal_sink(sdata);
        if (rc) {
            pa_log_error("async: pal sink open failed, error %d", rc);
            /* open_pal_sink can fail after pal_stream_open succeeded, leaving a
             * live handle with pal_sink_opened unset; the retry would leak it. */
            if (pal_sdata->stream_handle) {
                pal_stream_close(pal_sdata->stream_handle);
                pal_sdata->stream_handle = NULL;
            }
            return rc;
        }
    }

    if (pal_sdata->compressed) {
        rc = pa_pal_set_param(pal_sdata, PAL_PARAM_ID_CODEC_CONFIGURATION);
        if (rc) {
            pa_log_error("async: pa_pal_set_param failed, error %d", rc);
            goto fail;
        }
    }

    rc = pal_stream_start(pal_sdata->stream_handle);
    if (rc) {
        pa_log_error("async: pal_stream_start failed, error %d", rc);
        goto fail;
    }

    pal_sdata->standby = false;
    return 0;

fail:
    if (close_pal_sink(sdata))
        pa_log_error("async: could not close sink handle after failed start");
    return rc;
}

static void pa_pal_sink_worker_close(pa_pal_sink_data *sdata, const char *why) {
    pa_usec_t t0 = pa_rtclock_now();
    int rc = close_pal_sink(sdata);

    pa_log_info("async: %s stopclose (%s) took %llu us, rc %d", sdata->pa_sdata->sink->name, why,
                (unsigned long long)(pa_rtclock_now() - t0), rc);
}

static void pa_pal_sink_worker_func(void *userdata) {
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)userdata;
    pal_sink_data *pal_sdata = sdata->pal_sdata;
    pa_sink *sink = sdata->pa_sdata->sink;
    int target;
    uint32_t gen;
    bool have_cfg;
    uint32_t cfg_rate = 0;
    pal_audio_fmt_t cfg_fmt = 0;
    struct pal_channel_info cfg_ch;
    size_t cfg_buffer_size = 0;
    pa_sample_spec cfg_sample_spec;
    int rc;

    /* PAL start used to run on the realtime sink IO thread; keep its timing. */
    if (sink->core->realtime_scheduling)
        pa_thread_make_realtime(sink->core->realtime_priority);

    pa_mutex_lock(pal_sdata->worker_mutex);
    for (;;) {
        /* Wait on the generation, not the target: OPEN, CLOSED, OPEN arriving
         * while busy collapse to the same target, and the last OPEN still
         * needs its own START_DONE or the IO thread never renders again. */
        while (!pal_sdata->worker_quit &&
               (pal_sdata->worker_blocked ||
                (pal_sdata->worker_gen == pal_sdata->worker_applied_gen && !pal_sdata->write_pending)))
            pa_cond_wait(pal_sdata->worker_cond, pal_sdata->worker_mutex);

        if (pal_sdata->worker_quit)
            break;

        if (pal_sdata->worker_gen == pal_sdata->worker_applied_gen && pal_sdata->write_pending) {
            pa_memchunk wchunk = pal_sdata->write_chunk;
            uint32_t wgen = pal_sdata->write_gen;

            pa_memchunk_reset(&pal_sdata->write_chunk);
            pal_sdata->write_pending = false;
            pal_sdata->worker_busy = true;
            pa_mutex_unlock(pal_sdata->worker_mutex);

            pa_pal_sink_worker_write(sdata, wgen, &wchunk);
            if (wchunk.memblock)
                pa_memblock_unref(wchunk.memblock);

            pa_mutex_lock(pal_sdata->worker_mutex);
            pal_sdata->worker_busy = false;
            pa_cond_signal(pal_sdata->worker_cond, 1);
            continue;
        }

        target = pal_sdata->worker_target;
        gen = pal_sdata->worker_gen;
        have_cfg = pal_sdata->pending_cfg;
        if (have_cfg) {
            cfg_rate = pal_sdata->pending_rate;
            cfg_fmt = pal_sdata->pending_fmt;
            cfg_ch = pal_sdata->pending_ch;
            cfg_buffer_size = pal_sdata->pending_buffer_size;
            cfg_sample_spec = pal_sdata->pending_sample_spec;
            pal_sdata->pending_cfg = false;
        }
        pal_sdata->worker_busy = true;
        pa_mutex_unlock(pal_sdata->worker_mutex);

        if (have_cfg) {
            if (sdata->pal_sink_opened)
                pa_pal_sink_worker_close(sdata, "reconfigure");

            pal_sdata->stream_attributes->out_media_config.aud_fmt_id = cfg_fmt;
            pal_sdata->stream_attributes->out_media_config.sample_rate = cfg_rate;
            pal_sdata->stream_attributes->out_media_config.ch_info = cfg_ch;
            pal_sdata->pal_device->config.sample_rate = cfg_rate;
            pal_sdata->buffer_size = cfg_buffer_size;
            pal_sdata->worker_sample_spec = cfg_sample_spec;
        }

        if (target == PA_PAL_SINK_TARGET_OPEN) {
            /* Already started when a superseded CLOSED never ran. */
            if (pal_sdata->standby) {
                pa_usec_t t0 = pa_rtclock_now();

                rc = pa_pal_sink_worker_open_and_start(sdata);
                pa_log_info("async: %s openstart took %llu us, rc %d", sink->name,
                            (unsigned long long)(pa_rtclock_now() - t0), rc);
            } else {
                rc = 0;
            }

            if (rc == 0) {
                pal_sdata->bytes_written = 0;
                pal_sdata->ts_valid = false;
                pa_asyncmsgq_post(sdata->pa_sdata->thread_mq.inq, PA_MSGOBJECT(sink),
                                  PA_QAL_SINK_MESSAGE_START_DONE, PA_UINT_TO_PTR(gen), 0, NULL, NULL);
            }
            else {
                pal_sink_start_failed_msg *msg = pa_xnew0(pal_sink_start_failed_msg, 1);

                msg->sink = pa_sink_ref(sink);
                msg->gen = gen;
                pa_asyncmsgq_post(sdata->pa_sdata->thread_mq.outq, PA_MSGOBJECT(msg->sink),
                                  PA_QAL_SINK_MESSAGE_START_FAILED, msg, 0, NULL,
                                  pa_pal_sink_start_failed_msg_free);
            }
        } else if (sdata->pal_sink_opened) {
            pa_pal_sink_worker_close(sdata, "suspend");
        }

        pa_mutex_lock(pal_sdata->worker_mutex);
        pal_sdata->worker_applied_gen = gen;
        pal_sdata->worker_busy = false;
        pa_cond_signal(pal_sdata->worker_cond, 1);
    }
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

static void pa_pal_sink_worker_queue_write(pal_sink_data *pal_sdata, pa_memchunk *chunk, uint32_t gen) {
    pa_mutex_lock(pal_sdata->worker_mutex);
    if (pal_sdata->write_chunk.memblock)
        pa_memblock_unref(pal_sdata->write_chunk.memblock);
    pal_sdata->write_chunk = *chunk;
    pal_sdata->write_gen = gen;
    pal_sdata->write_pending = true;
    pa_cond_signal(pal_sdata->worker_cond, 1);
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

/* Called from the IO thread; never blocks on PAL. */
static void pa_pal_sink_worker_request(pal_sink_data *pal_sdata, int target, uint32_t gen) {
    pa_mutex_lock(pal_sdata->worker_mutex);
    pal_sdata->worker_target = target;
    pal_sdata->worker_gen = gen;
    pa_cond_signal(pal_sdata->worker_cond, 1);
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

/* Called from the main thread before rare paths that touch PAL directly
 * (port, format, teardown); blocking there is acceptable. */
static void pa_pal_sink_worker_wait_idle(pal_sink_data *pal_sdata) {
    if (!pal_sdata->async_start || !pal_sdata->worker)
        return;

    pa_mutex_lock(pal_sdata->worker_mutex);
    while (pal_sdata->worker_busy || pal_sdata->worker_gen != pal_sdata->worker_applied_gen)
        pa_cond_wait(pal_sdata->worker_cond, pal_sdata->worker_mutex);
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

static void pa_pal_sink_worker_begin_direct_access(pal_sink_data *pal_sdata) {
    if (!pal_sdata->async_start || !pal_sdata->worker)
        return;

    pa_mutex_lock(pal_sdata->worker_mutex);
    while (pal_sdata->worker_blocked || pal_sdata->worker_busy || pal_sdata->write_pending ||
           pal_sdata->worker_gen != pal_sdata->worker_applied_gen)
        pa_cond_wait(pal_sdata->worker_cond, pal_sdata->worker_mutex);
    pal_sdata->worker_blocked = true;
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

static void pa_pal_sink_worker_end_direct_access(pal_sink_data *pal_sdata) {
    if (!pal_sdata->async_start || !pal_sdata->worker)
        return;

    pa_mutex_lock(pal_sdata->worker_mutex);
    pal_sdata->worker_blocked = false;
    pa_cond_signal(pal_sdata->worker_cond, 1);
    pa_mutex_unlock(pal_sdata->worker_mutex);
}

static bool pa_pal_sink_worker_gen_current(pal_sink_data *pal_sdata, uint32_t gen) {
    bool current;

    pa_mutex_lock(pal_sdata->worker_mutex);
    current = gen == pal_sdata->worker_gen;
    pa_mutex_unlock(pal_sdata->worker_mutex);

    return current;
}

static int pa_pal_sink_worker_create(pa_pal_sink_data *sdata, const char *sink_name) {
    pal_sink_data *pal_sdata = sdata->pal_sdata;
    char *name;

    pal_sdata->worker_mutex = pa_mutex_new(false, false);
    pal_sdata->worker_cond = pa_cond_new();
    pal_sdata->worker_target = PA_PAL_SINK_TARGET_CLOSED;
    pal_sdata->worker_gen = 0;
    pal_sdata->worker_applied_gen = 0;
    pal_sdata->worker_blocked = false;

    name = pa_sprintf_malloc("%s-pal", sink_name);
    pal_sdata->worker = pa_thread_new(name, pa_pal_sink_worker_func, sdata);
    pa_xfree(name);

    if (!pal_sdata->worker) {
        pa_log_error("Could not spawn async-start worker for %s", sink_name);
        return -1;
    }

    return 0;
}

static void pa_pal_sink_worker_free(pal_sink_data *pal_sdata) {
    if (pal_sdata->worker) {
        pa_pal_sink_worker_wait_idle(pal_sdata);

        pa_mutex_lock(pal_sdata->worker_mutex);
        pal_sdata->worker_quit = true;
        pa_cond_signal(pal_sdata->worker_cond, 1);
        pa_mutex_unlock(pal_sdata->worker_mutex);

        pa_thread_free(pal_sdata->worker);
        pal_sdata->worker = NULL;
    }

    if (pal_sdata->write_chunk.memblock) {
        pa_memblock_unref(pal_sdata->write_chunk.memblock);
        pa_memchunk_reset(&pal_sdata->write_chunk);
    }

    if (pal_sdata->worker_cond) {
        pa_cond_free(pal_sdata->worker_cond);
        pal_sdata->worker_cond = NULL;
    }

    if (pal_sdata->worker_mutex) {
        pa_mutex_free(pal_sdata->worker_mutex);
        pal_sdata->worker_mutex = NULL;
    }
}

/* Main thread: a worker start failed after SET_STATE already succeeded. Mirror
 * the synchronous failure (sink suspended, next new input retries) but kill
 * client streams so e.g. paplay fails instead of waiting on a sink that never
 * renders. Module-owned inputs (echo-cancel, loopback) are left attached;
 * killing them would unload those modules. */
static void pa_pal_sink_handle_start_failed(pa_sink *s, uint32_t gen) {
    pal_sink_data *pal_sdata = ((pa_pal_sink_data *)s->userdata)->pal_sdata;
    pa_idxset *victims;
    pa_sink_input *i;
    uint32_t idx;

    if (!PA_SINK_IS_LINKED(s->state))
        return;

    /* A later suspend/resume may already have succeeded; don't kill its clients. */
    if (!pa_pal_sink_worker_gen_current(pal_sdata, gen)) {
        pa_log_info("async: ignoring stale start failure on %s", s->name);
        return;
    }

    victims = pa_idxset_new(NULL, NULL);
    PA_IDXSET_FOREACH(i, s->inputs, idx) {
        if (i->client)
            pa_idxset_put(victims, pa_sink_input_ref(i), NULL);
    }

    if (!pa_pal_sink_worker_gen_current(pal_sdata, gen)) {
        pa_log_info("async: ignoring stale start failure on %s", s->name);
        while ((i = pa_idxset_steal_first(victims, NULL)))
            pa_sink_input_unref(i);
        pa_idxset_free(victims, NULL);
        return;
    }

    pa_log_error("async: PAL start failed on %s, killing %u client input(s)", s->name, pa_idxset_size(victims));

    while ((i = pa_idxset_steal_first(victims, NULL))) {
        if (PA_SINK_INPUT_IS_LINKED(i->state))
            pa_sink_input_kill(i);
        pa_sink_input_unref(i);
    }
    pa_idxset_free(victims, NULL);

    if (pa_pal_sink_worker_gen_current(pal_sdata, gen))
        pa_sink_suspend(s, true, PA_SUSPEND_IDLE);
}

static int pa_pal_sink_set_port_cb(pa_sink *s, pa_device_port *p) {
    pa_pal_card_port_device_data *port_device_data;
    pa_pal_card_port_device_data *active_port_device_data;
    pa_assert(s);
    pa_assert(p);
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)s->userdata;
    pal_param_device_connection_t param_device_connection;
    pa_device_port *switch_port = NULL;
    pa_pal_card_port_device_data *switch_port_device_data = NULL;
    pal_device_id_t old_device_id, new_device_id;
    size_t nbytes = 0;
    int ret = 0;
    bool no_stream;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);
    pa_assert(sdata->pal_sdata->pal_device);

    pa_pal_sink_worker_begin_direct_access(sdata->pal_sdata);
    /* After a failed async start the sink is opened with no PAL stream: still
    * record the new device so the retry opens it, but skip the live switch. */
    no_stream = sdata->pal_sdata->async_start && !sdata->pal_sdata->stream_handle;

    if (PA_SINK_IS_OPENED(s->state) && !no_stream)
        pa_assert(sdata->pal_sdata->stream_handle);

    port_device_data = PA_DEVICE_PORT_DATA(p);
    pa_assert(port_device_data);

    active_port_device_data = PA_DEVICE_PORT_DATA(s->active_port);
    pa_assert(active_port_device_data);

    param_device_connection.id = port_device_data->device;
    switch_port = p;
    switch_port_device_data = port_device_data;

    if (port_device_data->device == PAL_DEVICE_OUT_AUX_DIGITAL ||
                    active_port_device_data->device == PAL_DEVICE_OUT_AUX_DIGITAL) {
        param_device_connection.id = PAL_DEVICE_OUT_AUX_DIGITAL;
        switch_port = pa_pal_util_get_port_from_device(s->ports, param_device_connection.id);
        if (switch_port) {
            switch_port_device_data = PA_DEVICE_PORT_DATA(switch_port);
            param_device_connection.device_config.dp_config.controller = 0;
            param_device_connection.device_config.dp_config.stream = 0;
        }
    } else if (port_device_data->device == PAL_DEVICE_OUT_HDMI ||
                    active_port_device_data->device == PAL_DEVICE_OUT_HDMI) {
        param_device_connection.id = PAL_DEVICE_OUT_HDMI;
        switch_port = pa_pal_util_get_port_from_device(s->ports, param_device_connection.id);
        if (switch_port) {
            switch_port_device_data = PA_DEVICE_PORT_DATA(switch_port);
            param_device_connection.device_config.dp_config.controller = 1;
            param_device_connection.device_config.dp_config.stream = 0;
        }
    } else if (port_device_data->device == PAL_DEVICE_OUT_USB_HEADSET ||
                    active_port_device_data->device == PAL_DEVICE_OUT_USB_HEADSET) {
        param_device_connection.id = PAL_DEVICE_OUT_USB_HEADSET;
        switch_port = pa_pal_util_get_port_from_device(s->ports, param_device_connection.id);
        if (switch_port) {
            switch_port_device_data = PA_DEVICE_PORT_DATA(switch_port);
            pa_pal_jack_usb_device_address_t *usb_addr;
            ret = pa_proplist_get(switch_port->proplist, PA_PROP_USB_ADDR, (void *)&usb_addr, &nbytes);
            if (PA_UNLIKELY(ret)) {
                pa_log_error("Get usb out address failed %d", ret);
                goto end;
            }
            param_device_connection.device_config.usb_addr.card_id = usb_addr->card_id;
            param_device_connection.device_config.usb_addr.device_num = usb_addr->device_num;
        }
    }

    if (!switch_port || !switch_port_device_data) {
        pa_log_error("Unsupported port");
        goto end;
    }

    if (PA_SINK_IS_RUNNING(s->state) && !no_stream) {
        pa_mutex_lock(sdata->pal_sdata->mutex);
        ret = pa_pal_util_set_device(sdata->pal_sdata->stream_handle, port_device_data->device,
                                                            &param_device_connection);
        pa_mutex_unlock(sdata->pal_sdata->mutex);
        if (PA_UNLIKELY(ret)) {
            pa_log_error("Set device %d of stream_handle %p failed %d", param_device_connection.id,
                                            sdata->pal_sdata->stream_handle, ret);
            goto end;
        }
    }
    old_device_id = sdata->pal_sdata->pal_device->id;
    new_device_id = port_device_data->device;
    sdata->pal_sdata->pal_device->id = port_device_data->device;
    if (sdata->pal_sdata->pal_device->id == PAL_DEVICE_OUT_USB_HEADSET) {
        sdata->pal_sdata->pal_device->address.card_id = param_device_connection.device_config.usb_addr.card_id;
        sdata->pal_sdata->pal_device->address.device_num = param_device_connection.device_config.usb_addr.device_num;
    }

    if (port_device_data->pal_devicepp_config)
        pa_strlcpy(sdata->pal_sdata->pal_device->custom_config.custom_key, port_device_data->pal_devicepp_config,
                        sizeof(sdata->pal_sdata->pal_device->custom_config.custom_key));
    else
        pa_strlcpy(sdata->pal_sdata->pal_device->custom_config.custom_key, "",
                        sizeof(sdata->pal_sdata->pal_device->custom_config.custom_key));

    pa_log_info("%s Set port of %p to %s", __func__, sdata->pal_sdata, p->name);
    if (PA_SINK_IS_RUNNING(s->state) && !no_stream && (!sdata->pal_sdata->compressed) &&
       (old_device_id == PAL_DEVICE_OUT_USB_HEADSET ||
        new_device_id == PAL_DEVICE_OUT_USB_HEADSET)) {
        ret = restart_pal_sink(s, sdata->pal_sdata->encoding, &sdata->pa_sdata->sink->sample_spec,
                                &sdata->pa_sdata->sink->channel_map, port_device_data,
                                sdata->pal_sdata->stream_attributes->type, sdata->pal_sdata->index, sdata,
                                (uint32_t)sdata->pal_sdata->buffer_size, sdata->pal_sdata->buffer_count, true);
        pa_log_info("%s: restart stream, ret: %d", __func__, ret);
    }

end:
    pa_pal_sink_worker_end_direct_access(sdata->pal_sdata);
    return ret;
}

static int pa_pal_sink_set_state_in_io_thread_cb(pa_sink *s, pa_sink_state_t new_state, pa_suspend_cause_t new_suspend_cause PA_GCC_UNUSED)
{
    pa_pal_sink_data *sdata = NULL;
    int r = 0;

    pa_assert(s);

    sdata = (pa_pal_sink_data *)(s->userdata);
    pa_assert(sdata);

    pa_log_debug("Sink new state is: %d", new_state);

    if (sdata->pal_sdata->async_start) {
        pal_sink_data *pal_sdata = sdata->pal_sdata;

        if (PA_SINK_IS_OPENED(new_state) && !PA_SINK_IS_OPENED(s->thread_info.state)) {
            pal_sdata->ready = false;
            pal_sdata->write_in_flight = false;
            pa_pal_sink_worker_request(pal_sdata, PA_PAL_SINK_TARGET_OPEN, ++pal_sdata->io_gen);
        } else if (new_state == PA_SINK_SUSPENDED) {
            pal_sdata->ready = false;
            pal_sdata->write_in_flight = false;
            pa_pal_sink_worker_request(pal_sdata, PA_PAL_SINK_TARGET_CLOSED, ++pal_sdata->io_gen);
        }

        return 0;
    }

    if (PA_SINK_IS_OPENED(new_state) && !PA_SINK_IS_OPENED(s->thread_info.state))
        r = pa_pal_sink_start(sdata);
    else if (new_state == PA_SINK_SUSPENDED)
        r = pa_pal_sink_standby(sdata);

    return r;
}

static int pa_pal_sink_io_process_msg(pa_msgobject *o, int code, void *data, int64_t offset, pa_memchunk *chunk) {

    pa_pal_sink_data *sdata = (pa_pal_sink_data *)(PA_SINK(o)->userdata);

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pa_sdata->sink);

#ifdef SINK_DEBUG
    pa_log_debug("Fcun:%s recevied msg %d\n", __func__, code);
#endif

/* FIXME: Add callback function once pal_stream_get_param is enabled */
    switch (code) {
        case PA_SINK_MESSAGE_GET_LATENCY:
            *((int64_t*) data) = pa_pal_sink_get_latency(sdata);
            return 0;

        case PA_QAL_SINK_MESSAGE_DRAIN_READY:
            pa_sink_drain_complete(sdata->pa_sdata->sink);
            return 0;

#ifdef ENABLE_SSR_RECOVERY
        case PA_QAL_SINK_MESSAGE_SSR_RECOVERY:
            sdata->pal_sdata->bytes_written = 0;
            return 0;
#endif

        case PA_QAL_SINK_MESSAGE_PREPARE_START:
            if (sdata->pal_sdata->async_start) {
                sdata->pal_sdata->ready = false;
                pa_pal_sink_worker_request(sdata->pal_sdata, PA_PAL_SINK_TARGET_OPEN,
                                           ++sdata->pal_sdata->io_gen);
                return 0;
            }
            return pa_pal_sink_start(sdata);

        case PA_QAL_SINK_MESSAGE_START_DONE:
            /* Ignore a start that was superseded by a later suspend/resume. */
            if (PA_PTR_TO_UINT(data) == sdata->pal_sdata->io_gen &&
                PA_SINK_IS_OPENED(sdata->pa_sdata->sink->thread_info.state)) {
                sdata->pal_sdata->ready = true;
                sdata->pal_sdata->write_in_flight = false;
                sdata->pal_sdata->write_backoff_until = 0;
                sdata->pal_sdata->io_latency_us = 0;
                sdata->pal_sdata->io_ts_valid = false;
            }
            return 0;

        case PA_QAL_SINK_MESSAGE_WRITE_DONE: {
            pal_sink_write_done *done = data;
            pal_sink_data *pal_sdata = sdata->pal_sdata;

            if (done->gen != pal_sdata->io_gen)
                return 0;

            pal_sdata->write_in_flight = false;
            pal_sdata->io_latency_us = done->latency_us;
            pal_sdata->io_ts_valid = done->ts_valid;
            pal_sdata->io_ts_session_time = done->ts_session_time;
            if (done->rc)
                pal_sdata->write_backoff_until = pa_rtclock_now() + pal_sdata->sink_latency_us;
            return 0;
        }

        case PA_QAL_SINK_MESSAGE_START_FAILED: {
            pal_sink_start_failed_msg *msg = data;

            /* Delivered on the main thread via thread_mq.outq. */
            pa_pal_sink_handle_start_failed(msg->sink, msg->gen);
            return 0;
        }

        default:
             break;
    }

    return pa_sink_process_msg(o, code, data, offset, chunk);
}

static int pa_pal_sink_reconfigure_cb(pa_sink *s, pa_sample_spec *spec, bool passthrough) {
    pa_pal_sink_data *sdata = NULL;
    pa_sink_data *pa_sdata = NULL;
    pal_sink_data *pal_sdata = NULL;
    pa_pal_card_port_device_data *port_device_data = NULL;
    pa_channel_map new_map;
    pa_sample_spec tmp_spec;
    pa_volume_t volume;
    float gain ;

    bool supported = false;
    uint32_t i;
    int rc = 0;
    uint32_t old_rate;
    size_t new_buffer_size;

    pa_assert(s);
    pa_assert(spec);

    sdata = (pa_pal_sink_data *) s->userdata;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pal_sdata);

    pa_log_debug("%s", __func__);

    pa_sdata = sdata->pa_sdata;
    pal_sdata = sdata->pal_sdata;
    tmp_spec = *spec;
    pal_stream_type_t stream_type = pal_sdata->stream_attributes->type;
    gain = ((float) pa_cvolume_max(&s->reference_volume) * (float)PAL_MAX_GAIN) / (float)PA_VOLUME_NORM;
    volume = (pa_volume_t) roundf((float) gain * PA_VOLUME_NORM / PAL_MAX_GAIN);
    for (i = 0; i < ARRAY_SIZE(supported_sink_rates) ; i++) {
        if (spec->rate == supported_sink_rates[i]) {
            supported = true;
            break;
        }
    }

    if (!supported) {
        pa_log_info("Sink does not support sample rate of %d Hz", spec->rate);
        return -1;
    }

    if (!PA_SINK_IS_OPENED(s->state)) {
        pa_channel_map_init_auto(&new_map, spec->channels, PA_CHANNEL_MAP_DEFAULT);

        old_rate = pa_sdata->sink->sample_spec.rate; /* take backup */
        pa_sdata->sink->sample_spec.rate = spec->rate;

        if (pa_sdata->avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_CHANNELS) {
            s->reference_volume.channels = tmp_spec.channels;
            pa_channel_map_init_auto(&new_map, tmp_spec.channels, PA_CHANNEL_MAP_DEFAULT);
        } else {
            new_map = pa_sdata->sink->channel_map;
            tmp_spec.channels = pa_sdata->sink->sample_spec.channels;
        }

        /* find nearest suitable format */
        if (pa_sdata->avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_BIT_WIDTH)
            tmp_spec.format = pa_pal_sink_find_nearest_supported_pa_format(spec->format);
        else
            tmp_spec.format = pa_sdata->sink->sample_spec.format;

        /* find nearest suitable rate */
        if (pa_sdata->avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_SAMPLE_RATE)
            tmp_spec.rate = pa_pal_sink_find_nearest_supported_sample_rate(spec->rate);
        else
            tmp_spec.rate = pa_sdata->sink->sample_spec.rate;

        if (pal_sdata->async_start) {
            /* pa_sink_reconfigure() brackets this with suspend/resume, so the
             * worker may be mid open/close right now. Hand it the new config
             * instead of calling PAL here (which would stall the main loop)
             * or writing stream_attributes it may be reading. */
            struct pal_channel_info ch;
            pal_audio_fmt_t fmt;

            pa_mutex_lock(pal_sdata->worker_mutex);
            new_buffer_size = pal_sdata->pending_cfg ? pal_sdata->pending_buffer_size : pal_sdata->buffer_size;
            pa_mutex_unlock(pal_sdata->worker_mutex);

            if (pa_sdata->avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_ALL)
                new_buffer_size = sink_get_buffer_size(tmp_spec, stream_type);

            fmt = pa_pal_util_get_pal_format_from_pa_encoding(PA_ENCODING_PCM, pal_sdata->pal_snd_dec);
            if (!fmt || !pa_pal_channel_map_to_pal(&new_map, &ch)) {
                pa_sdata->sink->sample_spec.rate = old_rate;
                pa_log_error("%s: unsupported format or channel map", __func__);
                return -1;
            }

            pa_mutex_lock(pal_sdata->worker_mutex);
            pal_sdata->pending_rate = tmp_spec.rate;
            pal_sdata->pending_fmt = fmt;
            pal_sdata->pending_ch = ch;
            pal_sdata->pending_buffer_size = new_buffer_size;
            pal_sdata->pending_sample_spec = tmp_spec;
            pal_sdata->pending_cfg = true;
            pa_mutex_unlock(pal_sdata->worker_mutex);

            pa_cvolume_set(&s->reference_volume, s->reference_volume.channels, volume);
        } else {
            if (pa_sdata->avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_ALL)
                pal_sdata->buffer_size = sink_get_buffer_size(tmp_spec, stream_type);

            port_device_data = PA_DEVICE_PORT_DATA(pa_sdata->sink->active_port);
            pa_cvolume_set(&s->reference_volume, s->reference_volume.channels, volume);
            rc = restart_pal_sink(s, PA_ENCODING_PCM, &tmp_spec, &new_map, port_device_data,
                    pal_sdata->stream_attributes->type, pal_sdata->index, sdata,
                    (uint32_t)pal_sdata->buffer_size, pal_sdata->buffer_count, false);
            if (PA_UNLIKELY(rc)) {
                pa_sdata->sink->sample_spec.rate = old_rate; /* restore old rate if failed */
                pa_log_error("Could create reopen pal sink, error %d", rc);
                return -1;
            }
        new_buffer_size = pal_sdata->buffer_size;
        }
        pa_sdata->sink->sample_spec = tmp_spec;
        pa_sdata->sink->channel_map = new_map;
        pa_sink_set_max_request(pa_sdata->sink, new_buffer_size);
        pa_sink_set_max_rewind(pa_sdata->sink, 0);
        pa_sink_set_fixed_latency(pa_sdata->sink, pal_sdata->sink_latency_us);
    }

    return rc;
}

static pa_idxset* pa_pal_sink_get_formats(pa_sink *s) {
    pa_pal_sink_data *sdata = NULL;

    pa_assert(s);

    sdata = (pa_pal_sink_data *) s->userdata;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);

    return pa_idxset_copy(sdata->pa_sdata->formats, (pa_copy_func_t) pa_format_info_copy);
}

static bool pa_pal_sink_set_format_cb(pa_sink *s, const pa_format_info *format) {
    pal_sink_data *pal_sdata;
    pa_sink_data *pa_sdata;
    pa_sample_spec ss;
    pa_channel_map map;
    pa_pal_card_port_device_data *port_device_data;
    char ch_map_buf[PA_CHANNEL_MAP_SNPRINT_MAX];
    char ss_buf[PA_SAMPLE_SPEC_SNPRINT_MAX];
    char fmt[PA_FORMAT_INFO_SNPRINT_MAX];
    bool ret = false;

    pa_pal_sink_data *sdata = (pa_pal_sink_data *)s->userdata;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pal_sdata);

    pa_sdata = sdata->pa_sdata;
    pal_sdata = sdata->pal_sdata;
    pa_pal_sink_worker_begin_direct_access(pal_sdata);

    if (format != NULL) {
        pa_log_debug("Negotiated format: %s", pa_format_info_snprint(fmt, sizeof(fmt), format));

        if (pa_format_info_is_compressed(format) == 0) {
            pa_log_error("%s: Format info structure is not compressed", __func__);
            goto exit;
        }

        if (pa_pal_util_set_pal_metadata_from_pa_format(format) < 0) {
            pa_log_error("%s: Failed to set metadata from format", __func__);
            goto exit;
        }

        pal_sdata->encoding = format->encoding;

        if (pa_format_info_to_sample_spec2(format, &ss, &map,
                    &pa_sdata->sink->sample_spec, &pa_sdata->sink->channel_map)) {
            pa_log_error("%s: Failed to obtain sample spec from format", __func__);
            goto exit;
        }

        if (pa_format_info_get_rate(format, &ss.rate) < 0) {
            pa_log_error("%s: Failed to obtain rate from format", __func__);
            goto exit;
        }

        if (pa_format_info_get_channels(format, &ss.channels) < 0) {
            pa_log_info("%s: Failed to obtain channels from format, set it to stereo", __func__);
            ss.channels = 2;
        }

        pa_pal_util_channel_map_init(&map, ss.channels);

        pa_log_info("%s: sink spec %s channel map, %s sample spec %s channel map %s", __func__,
              pa_sample_spec_snprint(ss_buf, sizeof(ss_buf), &pa_sdata->sink->sample_spec),
              pa_channel_map_snprint(ch_map_buf, sizeof(ch_map_buf), &pa_sdata->sink->channel_map),
              pa_sample_spec_snprint(ss_buf, sizeof(ss_buf), &ss),
              pa_channel_map_snprint(ch_map_buf, sizeof(ch_map_buf), &map));

       port_device_data = PA_DEVICE_PORT_DATA(pa_sdata->sink->active_port);

       if (restart_pal_sink(s, pal_sdata->encoding, &pa_sdata->sink->sample_spec, &map, port_device_data,
                                pal_sdata->stream_attributes->type, pal_sdata->index, sdata,
                                (uint32_t)pal_sdata->buffer_size, pal_sdata->buffer_count, false)) {
           pa_log_error("%s: Failed to restart pal_sink with %s encoding", __func__, format == NULL ? "default" : "requested");
           goto exit;
       } else {
           pa_log_info("%s: Started pal_sink with %s encoding", __func__, format == NULL ? "default" : "requested");
           ret = true;
       }
   } else {
          if (sdata->pal_sdata->stream_handle != NULL) {
          /* stream should be in paused state during flush */
          pal_stream_pause(sdata->pal_sdata->stream_handle);
          if (pal_stream_flush(sdata->pal_sdata->stream_handle) != 0) {
              pa_log_error("%s: stream flush failed", __func__);
          }
          } else
               pa_log_error("%s: Invalid stream handle", __func__);
        pa_log_debug("%s: Exit compress playback", __func__);
        ret = true;
   }

exit:
    pa_pal_sink_worker_end_direct_access(pal_sdata);
    return ret;
}

static int pa_pal_sink_drain_cb(pa_sink *s) {
    int rc = 0;
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)s->userdata;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);

    if (sdata->pal_sdata->async_start && !sdata->pal_sdata->ready)
        return -1;

    pa_pal_sink_worker_begin_direct_access(sdata->pal_sdata);
    pa_assert(sdata->pal_sdata->stream_handle);

    if (!PA_SINK_IS_OPENED(s->state)) {
        pa_pal_sink_worker_end_direct_access(sdata->pal_sdata);
        return rc;
    }

    pa_log_info("Func:%s", __func__);

    rc = pal_stream_drain(sdata->pal_sdata->stream_handle, PAL_DRAIN_PARTIAL);
    pa_pal_sink_worker_end_direct_access(sdata->pal_sdata);
    return rc;
}

static int pa_pal_sink_flush_cb(pa_sink *s) {
    int rc = 0;
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)s->userdata;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);

    if (sdata->pal_sdata->async_start && !sdata->pal_sdata->ready)
        return -1;

    pa_pal_sink_worker_begin_direct_access(sdata->pal_sdata);
    pa_assert(sdata->pal_sdata->stream_handle);

    if (!PA_SINK_IS_OPENED(s->state)) {
        pa_pal_sink_worker_end_direct_access(sdata->pal_sdata);
        return rc;
    }

    pa_log_info("Func:%s", __func__);

    /* stream should be in paused state during flush */
    pal_stream_pause(sdata->pal_sdata->stream_handle);

    rc = pal_stream_flush(sdata->pal_sdata->stream_handle);
    pa_pal_sink_worker_end_direct_access(sdata->pal_sdata);
    return rc;
}

static void pa_pal_sink_thread_func(void *userdata) {
    pa_pal_sink_data *sdata;
    pa_sink_data *pa_sdata;
    pal_sink_data *pal_sdata;
    uint32_t sink_buffer_size;
    pa_memchunk chunk;
    struct pal_buffer out_buf;
    memset(&chunk, 0, sizeof(pa_memchunk));

    void *data;
    int rc = -1;

    pa_assert(userdata);

    sdata = (pa_pal_sink_data *)userdata;
    pa_sdata = sdata->pa_sdata;
    pal_sdata = sdata->pal_sdata;
    sink_buffer_size = (uint32_t)pal_sdata->buffer_size;

    pa_log_debug("%s:\n", __func__);

    if ((pa_sdata->sink->core->realtime_scheduling)) {
        pa_log_info("%s:: Making io thread for %s as realtime with prio %d", __func__, pa_pal_sink_get_name_from_type(pal_sdata->stream_attributes->type),
                     pa_sdata->sink->core->realtime_priority);
        pa_thread_make_realtime(pa_sdata->sink->core->realtime_priority);
    }
    pa_thread_mq_install(&pa_sdata->thread_mq);

    memset(&out_buf, 0, sizeof(struct pal_buffer));

    while (true) {
        pa_rtpoll_set_timer_disabled(pa_sdata->rtpoll);

        if (pa_sdata->sink->thread_info.rewind_requested)
            pa_sink_process_rewind(pa_sdata->sink, 0);

        /* A compressed sink only renders in RUNNING, not in IDLE.
         * With async-start, hold off rendering until the worker's START_DONE:
         * sink-input data stays queued instead of being written to no stream. */
        if (((!pal_sdata->compressed && PA_SINK_IS_OPENED(pa_sdata->sink->thread_info.state)) ||
             PA_SINK_IS_RUNNING(pa_sdata->sink->thread_info.state)) &&
            (!pal_sdata->async_start || pal_sdata->ready)) {
            if (pal_sdata->async_write) {
                if (pal_sdata->write_in_flight) {
                    /* Wait for WRITE_DONE before queueing another PAL write. */
                } else if (pa_rtclock_now() < pal_sdata->write_backoff_until) {
                    pa_rtpoll_set_timer_absolute(pa_sdata->rtpoll, pal_sdata->write_backoff_until);
                } else {
                    pa_memchunk wchunk;

                    pa_sink_render_full(pa_sdata->sink, pal_sdata->buffer_size, &wchunk);
                    pa_pal_sink_worker_queue_write(pal_sdata, &wchunk, pal_sdata->io_gen);
                    pal_sdata->write_in_flight = true;
                }
            } else {
            /* Check if we need to resend previous buffer */
            if (!out_buf.buffer) {
                if (!pal_sdata->compressed) {
                    pa_sink_render_full(pa_sdata->sink, pal_sdata->buffer_size, &chunk);
                    pa_assert(chunk.length == pal_sdata->buffer_size);
                } else {
                    pa_sink_render(pa_sdata->sink, pal_sdata->buffer_size, &chunk);
                    pa_assert(chunk.length > 0);
                }

                data = pa_memblock_acquire(chunk.memblock);
                out_buf.buffer = (uint8_t*)data + chunk.index;
                out_buf.size = chunk.length;
                sink_buffer_size = chunk.length;
            } else {
                /* Update buffer offset and size based on last write size*/
                out_buf.buffer = (uint8_t *)out_buf.buffer + sink_buffer_size - out_buf.size;
            }

            pa_mutex_lock(pal_sdata->mutex);
            if (pal_sdata->stream_handle)
                rc = pal_stream_write(pal_sdata->stream_handle, &out_buf);
            pa_mutex_unlock(pal_sdata->mutex);

            if (rc < 0) {
                pa_log_error("Could not write data: %d", rc);
            } else if (pal_sdata->compressed && (rc >= 0) && (rc < (int)out_buf.size)) {
#ifdef SINK_DEBUG
                pa_log_debug("[%d]Func:%s Waiting for write done event, size %d written %d",
                    __LINE__, __func__, (int)out_buf.size, rc);
#endif
                /* Store pending bytes to be written, waiting write done event comes */
                out_buf.size = out_buf.size - rc;
                pa_fdsem_wait(pal_sdata->pal_fdsem);
#ifdef SINK_DEBUG
                pa_log_debug("[%d]Func:%s Async wake", __LINE__, __func__);
#endif
                pa_rtpoll_set_timer_absolute(pa_sdata->rtpoll, pa_rtclock_now());
            } else {
                pal_sdata->bytes_written += rc;
#ifdef SINK_DEBUG
                pa_log_debug("[%d]Func:%s Write data: size %d total %d", __LINE__, __func__, rc, pal_sdata->bytes_written);
#endif
#ifdef SINK_DUMP_ENABLED
                if ((rc = write(pal_sdata->write_fd, out_buf.buffer, out_buf.size)) < 0)
                    pa_log_error("write to fd failed %d", rc);
#endif
                /* Mark buffer as NULL, to indicate buffer has been consumed */
                out_buf.buffer = NULL;

                pa_memblock_release(chunk.memblock);
                pa_memblock_unref(chunk.memblock);

                pa_rtpoll_set_timer_absolute(pa_sdata->rtpoll, pa_rtclock_now());
            }
            }
        } else if (pa_sdata->sink->thread_info.state == PA_SINK_SUSPENDED) {
            /* if sink is suspended state then reset buffer otherwise it might end up sending incorrect buffer to pal_write */
            pa_log_debug("%d sink in suspended state. sending empty buffer \n", __LINE__);
            memset(&out_buf, 0, sizeof(struct pal_buffer));
        }

        rc = pa_rtpoll_run(pa_sdata->rtpoll);

        if (rc < 0) {
            pa_log_error("pa_rtpoll_run() returned an error: %d", rc);
            goto fail;
        }

        if (rc == 0)
            goto done;
    }

fail:
    pa_asyncmsgq_post(pa_sdata->thread_mq.outq, PA_MSGOBJECT(pa_sdata->sink->core), PA_CORE_MESSAGE_UNLOAD_MODULE, pa_sdata->sink->module, 0, NULL, NULL);
    pa_asyncmsgq_wait_for(pa_sdata->thread_mq.inq, PA_MESSAGE_SHUTDOWN);

done:
    pa_log_debug("Closing I/O thread");
}

static int32_t pa_pal_out_cb(pal_stream_handle_t *stream_handle,
                            uint32_t event_id, uint32_t *event_data,
                            uint32_t event_size, uint64_t cookie) {
    pal_sink_data *pal_sdata;
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)cookie;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);
    pa_assert(sdata->pa_sdata);

    pal_sdata = sdata->pal_sdata;

#ifdef SINK_DEBUG
    pa_log_debug("[%d]Func:%s Stream_handle (%p), event_id (%x), event_data (%p), cookie %" PRIu64
        "event_size (%d)", __LINE__, __func__, stream_handle, event_id, event_data, cookie, event_size);
#endif

    switch (event_id) {
        case PAL_STREAM_CBK_EVENT_WRITE_READY:
#ifdef SINK_DEBUG
            pa_log_debug("[%d]Func:%s Received event WRITE_READY for handle %p",
                    __LINE__, __func__, pal_sdata->stream_handle);
#endif
            /* Wake up QAL thread */
            pa_fdsem_post(pal_sdata->pal_fdsem);

            break;

        case PAL_STREAM_CBK_EVENT_PARTIAL_DRAIN_READY:
#ifdef SINK_DEBUG
            pa_log_debug("[%d]Func:%s Received event DRAIN_READY for handle %p",
                    __LINE__, __func__, pal_sdata->stream_handle);
#endif
            /* post drain complete to i/o thread */
            pa_asyncmsgq_post(sdata->pa_sdata->thread_mq.inq, PA_MSGOBJECT(sdata->pa_sdata->sink),
                                                PA_QAL_SINK_MESSAGE_DRAIN_READY, NULL, 0, NULL, NULL);

            break;

#ifdef ENABLE_SSR_RECOVERY
        case PAL_STREAM_CBK_EVENT_SSR_RECOVERY:
            pa_asyncmsgq_post(sdata->pa_sdata->thread_mq.inq,
                                PA_MSGOBJECT(sdata->pa_sdata->sink),
                                PA_QAL_SINK_MESSAGE_SSR_RECOVERY,
                                NULL, 0, NULL, NULL);
            break;
#endif

        default:
            pa_log_error("Unsupported event %d handle %p", event_id, pal_sdata->stream_handle);

            break;
    }

    return 0;
}

static int pa_pal_set_param(pal_sink_data *pal_sdata, uint32_t param_id) {
    int rc = -1;
    pal_param_payload *param_payload;

    param_payload = (pal_param_payload *) calloc (1, sizeof(pal_param_payload) + sizeof(pal_snd_dec_t));
    param_payload->payload_size = sizeof(pal_snd_dec_t);
    memcpy(param_payload->payload, pal_sdata->pal_snd_dec, param_payload->payload_size);
    rc = pal_stream_set_param(pal_sdata->stream_handle,
                               param_id, param_payload);
    free(param_payload);

    return rc;
}

int pa_pal_sink_set_a2dp_suspend(const char *prm_value)
{
    int ret = 0;
    pal_param_bta2dp_t param_bt_a2dp;

    pa_assert(prm_value);

    memset(&param_bt_a2dp, 0, sizeof(pal_param_bta2dp_t));
    param_bt_a2dp.a2dp_suspended = (!strcmp(prm_value, "true")) ? true : false;
    param_bt_a2dp.is_suspend_setparam = false;
    param_bt_a2dp.dev_id = PAL_DEVICE_OUT_BLUETOOTH_A2DP;

    ret = pal_set_param(PAL_PARAM_ID_BT_A2DP_SUSPENDED, (void *)&param_bt_a2dp,
            sizeof(pal_param_bta2dp_t));
    if (ret)
        pa_log_error("BT set param for a2dp suspend failed");

    return ret;
}

int pa_pal_sink_get_media_config(pa_pal_sink_handle_t *handle, pa_sample_spec *ss, pa_channel_map *map, pa_encoding_t *encoding) {
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)handle;
    pa_format_info *f;

    uint32_t i;
    int ret = -1;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pa_sdata->sink);

    *ss = sdata->pa_sdata->sink->sample_spec;
    *map = sdata->pa_sdata->sink->channel_map;

    PA_IDXSET_FOREACH(f, sdata->pa_sdata->formats, i) {
        /* currently a sink supports single format */
        *encoding = f->encoding;
        ret = 0;
        break;
    }

    return ret;
}

pa_idxset* pa_pal_sink_get_config(pa_pal_sink_handle_t *handle) {
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)handle;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_assert(sdata->pa_sdata->sink);

    return pa_pal_sink_get_formats(sdata->pa_sdata->sink);
}

static int open_pal_sink(pa_pal_sink_data *sdata) {
    int rc = 0;
    pal_buffer_config_t out_buf_cfg, in_buf_cfg;
    pal_sink_data *pal_sdata;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);

    pal_sdata = sdata->pal_sdata;

#ifdef SINK_DUMP_ENABLED
    char *file_name;
#endif

    pa_assert(pal_sdata);

    pa_log_debug("opening sink with configuration type = 0x%x, format %d, sample_rate %d, channels: %d",
                 pal_sdata->stream_attributes->type, pal_sdata->stream_attributes->out_media_config.aud_fmt_id,
                 pal_sdata->stream_attributes->out_media_config.sample_rate,
                 pal_sdata->stream_attributes->out_media_config.ch_info.channels);

    rc = pal_stream_open(pal_sdata->stream_attributes, 1, pal_sdata->pal_device, 0, NULL, pa_pal_out_cb, (uint64_t)sdata,
                             &pal_sdata->stream_handle);

    if (rc) {
        pal_sdata->stream_handle = NULL;
        pa_log_error("Could not open output stream %d", rc);
        goto exit;
    }

    pa_log_debug("pal sink opened %p", pal_sdata->stream_handle);

    /* FIXME: Update it by calling pal_stream_get_buffer_size */
    in_buf_cfg.buf_size = 0;
    in_buf_cfg.buf_count = 0;
    out_buf_cfg.buf_size = pal_sdata->buffer_size;
    if ((pal_sdata->pal_device->id == PAL_DEVICE_OUT_USB_HEADSET) && (!pal_sdata->compressed)) {
        out_buf_cfg.buf_size = PA_DEVICE_OUT_USB_HEADSET_BUFFER_SIZE;
        pa_log_info("%s: set buffer size: %d for usb device.", __func__, out_buf_cfg.buf_size);
    }

    out_buf_cfg.buf_count = pal_sdata->buffer_count;
    rc = pal_stream_set_buffer_size(pal_sdata->stream_handle, &in_buf_cfg, &out_buf_cfg);
    if (rc) {
        pa_log_error("pal_stream_set_buffer_size failed, error %d", rc);
        goto close_stream;
    }

    sdata->pal_sink_opened = true;

#ifdef SINK_DUMP_ENABLED
    file_name = pa_sprintf_malloc("/data/pcmdump_sink_%d", pal_sdata->index);

    pal_sdata->write_fd = open(file_name, O_RDWR | O_TRUNC | O_CREAT, S_IRWXU);
    if(pal_sdata->write_fd < 0)
        pa_log_error("Could not open write fd %d for sink index %d", pal_sdata->write_fd, pal_sdata->index);

    pa_xfree(file_name);
#endif

    goto exit;

close_stream:
    if (pal_sdata->stream_handle) {
        if (pal_stream_close(pal_sdata->stream_handle))
            pa_log_error("pal_stream_close failed after buffer size error");
        pal_sdata->stream_handle = NULL;
    }
    pal_sdata->standby = true;
    sdata->pal_sink_opened = false;

exit:
    return rc;
}

static int close_pal_sink(pa_pal_sink_data *sdata) {
    pal_sink_data *pal_sdata;
    pa_sink_data *pa_sdata;
    int rc = -1;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);
    pa_assert(sdata->pa_sdata);

    pal_sdata = sdata->pal_sdata;
    pa_sdata = sdata->pa_sdata;

    pa_assert(pal_sdata->stream_handle);
    pa_mutex_lock(pal_sdata->mutex);

    pa_log_debug("closing pal sink %p", pal_sdata->stream_handle);

    if (PA_UNLIKELY(pal_sdata->stream_handle == NULL)) {
        pa_log_error("Invalid sink handle %p", pal_sdata->stream_handle);
    } else {
        rc = pal_stream_stop(pal_sdata->stream_handle);

        if (PA_UNLIKELY(rc))
            pa_log_error("pal_stream_stop failed for %p error %d", pal_sdata->stream_handle, rc);

        rc = pal_stream_close(pal_sdata->stream_handle);
        if (PA_UNLIKELY(rc))
            pa_log_error("could not close sink handle %p, error %d", pal_sdata->stream_handle, rc);

        pal_sdata->stream_handle = NULL;
        pal_sdata->bytes_written = 0;
        pal_sdata->standby = true;
        pa_sdata->sink->sess_time = 0;
        sdata->pal_sink_opened = false;
    }

    pa_mutex_unlock(pal_sdata->mutex);
#ifdef SINK_DUMP_ENABLED
    close(pal_sdata->write_fd);
#endif

    return rc;
}

static int restart_pal_sink(pa_sink *s, pa_encoding_t encoding, pa_sample_spec *ss, pa_channel_map *map, pa_pal_card_port_device_data *port_device_data, pal_stream_type_t type,
                            int sink_id, pa_pal_sink_data *sdata,uint32_t buffer_size, uint32_t buffer_count, bool start_stream) {
    int rc;
    pal_audio_fmt_t pal_format;

    pa_assert(s);
    pa_assert(sdata->pal_sdata);

    if (PA_SINK_IS_OPENED(s->thread_info.state)) {
        rc = close_pal_sink(sdata);
        if (rc) {
            pa_log_error("close_pal_sink failed, error %d", rc);
            goto exit;
        }
    }

    pal_format = pa_pal_util_get_pal_format_from_pa_encoding(encoding, sdata->pal_sdata->pal_snd_dec);
    if (!pal_format) {
        pa_log_error("%s: unsupported format", __func__);
        return -1;
    }

    sdata->pal_sdata->stream_attributes->out_media_config.aud_fmt_id = pal_format;
    sdata->pal_sdata->stream_attributes->out_media_config.sample_rate = ss->rate;
    sdata->pal_sdata->pal_device->config.sample_rate = ss->rate;
    if (!pa_pal_channel_map_to_pal(map, &sdata->pal_sdata->stream_attributes->out_media_config.ch_info)) {
        pa_log_error("%s: unsupported channel map", __func__);
        return -1;
    }

    if (start_stream)
        rc = pa_pal_sink_start(sdata);
    else
        rc = open_pal_sink(sdata);
    if (rc) {
        pa_log_error("%s failed during re-create, error %d", (start_stream? "pa_pal_sink_start": "open_pal_sink"), rc);
    }

exit:
    return rc;
}

static int free_pal_sink(pa_pal_sink_data *sdata) {
    int rc = 0;

    pa_assert(sdata);
    pa_assert(sdata->pal_sdata);

    if (!sdata->pal_sdata->standby) {
        rc = close_pal_sink(sdata);
        if (rc) {
            pa_log_error("close_pal_sink failed, error %d", rc);
        }
    }

    pa_mutex_free(sdata->pal_sdata->mutex);
    pa_xfree(sdata->pal_sdata->stream_attributes);
    pa_xfree(sdata->pal_sdata->pal_snd_dec);
    pa_xfree(sdata->pal_sdata->pal_device);
    pa_xfree(sdata->pal_sdata);
    sdata->pal_sdata = NULL;

    return rc;
}

static int create_pal_sink(pa_pal_sink_config *sink, pa_pal_card_port_device_data *port_device_data, pa_pal_sink_data *sdata) {
    int rc = 0;

    sdata->pal_sdata = pa_xnew0(pal_sink_data, 1);
    sdata->pal_sdata->mutex = pa_mutex_new(false /* recursive  */, false /* inherit_priority */);
    sdata->pal_sdata->pal_fdsem = pa_fdsem_new();
    if (!sdata->pal_sdata->pal_fdsem) {
        pa_log_error("Could not create pal fdsem");
        return -1;
    }

    rc = pa_pal_sink_fill_info(sink, sdata->pal_sdata, port_device_data, PAL_AUDIO_FMT_DEFAULT_PCM);
    if (rc) {
        pa_log_error("pal sink init failed, error %d", rc);
        pa_xfree(sdata->pal_sdata);
        sdata->pal_sdata = NULL;
        return rc;
    }

    sdata->pal_sdata->async_start = sink->async_start;
    sdata->pal_sdata->worker_sample_spec = sink->default_spec;
    /* set_volume_cb calls PAL on the main thread with the stream handle, which
     * would race the worker's open/close. */
    if (sink->async_start && sink->use_hw_volume) {
        pa_log_warn("%s: async-start is not supported with use-hw-volume, disabling", sink->name);
        sdata->pal_sdata->async_start = false;
    }

    return rc;
}

static int pa_pal_sink_free_common_resources(pa_pal_sink_data *sdata) {
    pa_assert(sdata);

    if (sdata->fdsem)
        pa_fdsem_free(sdata->fdsem);

    return 0;
}

static int pa_pal_sink_alloc_common_resources(pa_pal_sink_data *sdata) {
    pa_assert(sdata);

   sdata->fdsem = pa_fdsem_new();
   if (!sdata->fdsem) {
       pa_log_error("Could not create fdsem");
       return -1;
   }

   return 0;
}

static int create_pa_sink(pa_module *m, char *sink_name, char *description, pa_idxset *formats, pa_sample_spec *ss, pa_channel_map *map, bool use_hw_volume, uint32_t alternate_sample_rate, pa_card *card,
                          pa_pal_card_avoid_processing_config_id_t avoid_config_processing, pa_hashmap *ports, const char *driver, pa_pal_sink_data *sdata, bool suspend_on_create) {
    pa_sink_new_data new_data;
    pa_sink_data *pa_sdata;
    pa_device_port *port;
    pa_format_info *format;
    pa_format_info *in_format;

    void *state;
    uint32_t i;
    bool port_sink_mapping = false;

    pa_assert(sdata->pal_sdata);

    pa_sdata = pa_xnew0(pa_sink_data, 1);
    pa_sink_new_data_init(&new_data);
    new_data.driver = driver;
    new_data.module = m;
    new_data.card = card;

    sdata->pa_sdata = pa_sdata;

    pa_sdata->rtpoll = pa_rtpoll_new();
    pa_thread_mq_init(&pa_sdata->thread_mq, m->core->mainloop, pa_sdata->rtpoll);

    pa_sink_new_data_set_name(&new_data, sink_name);

    pa_log_info("ss->rate %d ss->channels %d", ss->rate, ss->channels);
    pa_sink_new_data_set_sample_spec(&new_data, ss);
    pa_sink_new_data_set_channel_map(&new_data, map);

    if (avoid_config_processing & PA_PAL_CARD_AVOID_PROCESSING_FOR_ALL){
        new_data.avoid_resampling_is_set = true;
        new_data.avoid_resampling = true;
    }
    else{
        new_data.avoid_resampling_is_set = false;
        new_data.avoid_resampling = false;

    }

    if (alternate_sample_rate == PA_ALTERNATE_SINK_RATE)
        pa_sink_new_data_set_alternate_sample_rate(&new_data, alternate_sample_rate);
    else if (alternate_sample_rate > 0)
        pa_log_error("%s: unsupported alternative sample rate %d",__func__, alternate_sample_rate);

    /* associate port with sink */
    PA_HASHMAP_FOREACH(port, ports, state) {
        pa_log_debug("adding port %s to sink %s", port->name, sink_name);
        pa_assert_se(pa_hashmap_put(new_data.ports, port->name, port) == 0);
        port_sink_mapping = true;
        pa_device_port_ref(port);
    }

    if (!port_sink_mapping) {
        pa_log_error("%s: sink_name %s creation failed as no port mapped, ",__func__, sink_name);
        goto fail;
    }

    pa_proplist_sets(new_data.proplist, PA_PROP_DEVICE_STRING, pa_pal_sink_get_name_from_type(sdata->pal_sdata->stream_attributes->type));
    pa_proplist_sets(new_data.proplist, PA_PROP_DEVICE_DESCRIPTION, description);

    if (suspend_on_create &&
        pa_pal_util_is_suspend_on_idle_module_loaded(m->core)) {
        new_data.suspend_cause = PA_SUSPEND_IDLE;
        pa_log_debug("Sink %s: will start suspended", sink_name);
    }

    pa_sdata->sink = pa_sink_new(m->core, &new_data, PA_SINK_HARDWARE | PA_SINK_LATENCY );
    pa_sink_new_data_done(&new_data);

    if (!pa_sdata->sink) {
        pa_log_error("Could not create pa sink");
        goto fail;
    }

    pa_log_debug("pa sink opened %p", pa_sdata->sink);

    pa_sdata->sink->userdata = (void *)sdata;
    pa_sdata->sink->parent.process_msg = pa_pal_sink_io_process_msg;
    pa_sdata->sink->set_state_in_io_thread = pa_pal_sink_set_state_in_io_thread_cb;
    pa_sdata->sink->set_port = pa_pal_sink_set_port_cb;
    pa_sdata->sink->reconfigure =
        (void (*)(pa_sink *, pa_sample_spec *, _Bool))pa_pal_sink_reconfigure_cb;
    pa_sdata->avoid_config_processing = avoid_config_processing;

    if (pa_idxset_size(formats) > 0 ) {
        pa_sdata->sink->get_formats = pa_pal_sink_get_formats;

        pa_sdata->formats = pa_idxset_new(NULL, NULL);

        PA_IDXSET_FOREACH(in_format, formats, i) {
            format = pa_format_info_copy(in_format);
            pa_idxset_put(pa_sdata->formats, format, NULL);
        }
    }

    pa_sdata->sink->set_format = pa_pal_sink_set_format_cb;
    pa_sdata->sink->drain = pa_pal_sink_drain_cb;
    pa_sdata->sink->flush = pa_pal_sink_flush_cb;
    pa_sdata->sink->sess_time = 0;

    pa_sink_set_asyncmsgq(pa_sdata->sink, pa_sdata->thread_mq.inq);
    pa_sink_set_rtpoll(pa_sdata->sink, pa_sdata->rtpoll);
    pa_sink_set_max_request(pa_sdata->sink, sdata->pal_sdata->buffer_size);
    pa_sink_set_max_rewind(pa_sdata->sink, 0);
    pa_sink_set_fixed_latency(pa_sdata->sink, sdata->pal_sdata->sink_latency_us);

    if (use_hw_volume) {
        pa_sdata->sink->n_volume_steps = PA_VOLUME_NORM+1; /* FIXME: What should be value */
        pa_sink_set_set_volume_callback(pa_sdata->sink, pa_pal_sink_set_volume_cb);
    }

    pa_sdata->thread = pa_thread_new(sink_name, pa_pal_sink_thread_func, sdata);
    if (PA_UNLIKELY(pa_sdata->thread == NULL)) {
        pa_log_error("Could not spawn I/O thread");
        goto fail;
    }

    /* Must exist before PREPARE_START: async PREPARE_START queues to the worker. */
    if (sdata->pal_sdata->async_start) {
        if (pa_pal_sink_worker_create(sdata, sink_name) < 0) {
            pa_log_warn("%s: async-start worker unavailable, using synchronous start", sink_name);
            pa_pal_sink_worker_free(sdata->pal_sdata);
            sdata->pal_sdata->async_start = false;
        } else {
            sdata->pal_sdata->async_write = !sdata->pal_sdata->compressed;
            pa_log_info("%s: async-start enabled, writes on worker: %s", sink_name,
                        pa_yes_no(sdata->pal_sdata->async_write));
        }
    }

    /* Start PAL before publishing. */
    if (pa_asyncmsgq_send(pa_sdata->thread_mq.inq,
                          PA_MSGOBJECT(pa_sdata->sink),
                          PA_QAL_SINK_MESSAGE_PREPARE_START,
                          NULL, 0, NULL)) {
        pa_log_error("Could not start sink %s", sink_name);
        goto fail;
    }

   pa_sink_put(pa_sdata->sink);

   return 0;

fail :
    if (sdata->pal_sink_opened)
        close_pal_sink(sdata);

    if (pa_sdata)
        free_pa_sink(sdata);

    return -1;
}

static int free_pa_sink(pa_pal_sink_data *sdata) {
    pa_sink_data *pa_sdata;

    pa_assert(sdata);
    pa_assert(sdata->pa_sdata);
    pa_sdata = sdata->pa_sdata;

    pa_log_debug("closing pa sink %p", sdata->pa_sdata->sink);

    if (pa_sdata->sink) {
        if (PA_SINK_IS_OPENED(pa_sdata->sink->thread_info.state))
            pa_sink_suspend(pa_sdata->sink, PA_SINK_SUSPENDED, PA_SUSPEND_USER);
        pa_sink_unlink(pa_sdata->sink);
    }

    /* Before the IO thread and its message queues go away: the worker posts to both. */
    if (sdata->pal_sdata)
        pa_pal_sink_worker_free(sdata->pal_sdata);

    if (pa_sdata->thread) {
        pa_asyncmsgq_send(pa_sdata->thread_mq.inq, NULL, PA_MESSAGE_SHUTDOWN, NULL, 0, NULL);
        pa_thread_free(pa_sdata->thread);
    }

    pa_thread_mq_done(&pa_sdata->thread_mq);

    if (pa_sdata->sink)
        pa_sink_unref(pa_sdata->sink);

    if (pa_sdata->formats)
        pa_idxset_free(pa_sdata->formats, (pa_free_cb_t) pa_format_info_free);

    if (pa_sdata->rtpoll)
        pa_rtpoll_free(pa_sdata->rtpoll);

    if (sdata->pal_sdata->pal_fdsem)
        pa_fdsem_free(sdata->pal_sdata->pal_fdsem);

    pa_xfree(pa_sdata);

    return 0;
}

bool pa_pal_sink_is_supported_sample_rate(uint32_t sample_rate) {
    bool supported = false;
    uint32_t i;

    for (i = 0; i < ARRAY_SIZE(supported_sink_rates) ; i++) {
        if (sample_rate == supported_sink_rates[i]) {
            supported = true;
            break;
        }
    }

    return supported;
}

int pa_pal_sink_create(pa_module *m, pa_card *card, const char *driver, const char *module_name, pa_pal_sink_config *sink, pa_pal_sink_handle_t **handle) {
    int rc = -1;
    pa_pal_sink_data *sdata;
    pa_device_port *card_port;
    pa_pal_card_port_config *sink_port;
    pa_hashmap *ports;
    pa_pal_card_port_device_data *port_device_data;

    char ss_buf[PA_SAMPLE_SPEC_SNPRINT_MAX];

    void *state;

    pa_assert(m);
    pa_assert(card);
    pa_assert(driver);
    pa_assert(module_name);
    pa_assert(sink);
    pa_assert(sink->name);
    pa_assert(sink->description);
    pa_assert(sink->formats);
    pa_assert(sink->ports);

    if (pa_hashmap_isempty(sink->ports)) {
        pa_log_error("%s: empty port list", __func__);
        goto exit;
    }

    /*convert config port to card port */
    ports = pa_hashmap_new(pa_idxset_string_hash_func, pa_idxset_string_compare_func);

    PA_HASHMAP_FOREACH(sink_port, sink->ports, state) {
        if ((card_port = pa_hashmap_get(card->ports, sink_port->name)))
            pa_hashmap_put(ports, card_port->name, card_port);
    }

    /* first entry is default device */
    card_port = pa_hashmap_first(ports);
    port_device_data = PA_DEVICE_PORT_DATA(card_port);
    pa_assert(port_device_data);

    pa_log_info("%s: creating sink with ss %s", __func__, pa_sample_spec_snprint(ss_buf, sizeof(ss_buf), &sink->default_spec));

    sdata = pa_xnew0(pa_pal_sink_data, 1);

    rc = pa_pal_sink_alloc_common_resources(sdata);
    if (PA_UNLIKELY(rc)) {
        pa_log_error("Could pa_pal_sink_alloc_common_resources, error %d", rc);
        pa_xfree(sdata);
        sdata = NULL;
        goto exit;
    }

    rc = create_pal_sink(sink, port_device_data, sdata);
    if (PA_UNLIKELY(rc))  {
        pa_log_error("Could create open pal sink, error %d", rc);
        pa_pal_sink_free_common_resources(sdata);
        pa_xfree(sdata);
        sdata = NULL;
        goto exit;
    }

    rc = pa_pal_fill_dynamic_port_info(card_port, sdata->pal_sdata->pal_device);
    if (PA_UNLIKELY(rc)) {
        pa_log_error("fill dynamic port(%s) info failed %d", card_port->name, rc);
    }

    rc = create_pa_sink(m, sink->name, sink->description, sink->formats, &sink->default_spec, &sink->default_map, sink->use_hw_volume, sink->alternate_sample_rate, card, sink->avoid_config_processing, ports, driver, sdata, sink->suspend_on_create);
    pa_hashmap_free(ports);
    if (PA_UNLIKELY(rc)) {
        pa_log_error("Could not create pa sink for sink %s, error %d", sink->name, rc);
        free_pal_sink(sdata);
        pa_pal_sink_free_common_resources(sdata);
        pa_xfree(sdata);
        sdata = NULL;
        goto exit;
    }

    *handle = (pa_pal_sink_handle_t *)sdata;
    pa_idxset_put(mdata->sinks, sdata, NULL);

exit:
    return rc;
}

void pa_pal_sink_close(pa_pal_sink_handle_t *handle) {
    pa_pal_sink_data *sdata = (pa_pal_sink_data *)handle;

    pa_assert(sdata);

    free_pa_sink(sdata);
    free_pal_sink(sdata);
    pa_pal_sink_free_common_resources(sdata);

    pa_idxset_remove_by_data(mdata->sinks, sdata, NULL);

    pa_xfree(sdata);
}

void pa_pal_sink_module_deinit() {

    pa_assert(mdata);

    pa_idxset_free(mdata->sinks, NULL);

    pa_xfree(mdata);
    mdata = NULL;
}

void pa_pal_sink_module_init() {

    mdata = pa_xnew0(pa_pal_sink_module_data, sizeof(pa_pal_sink_module_data));

    mdata->sinks = pa_idxset_new(NULL, NULL);
}
