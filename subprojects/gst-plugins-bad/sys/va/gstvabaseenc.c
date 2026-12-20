/* GStreamer
 *  Copyright (C) 2022 Intel Corporation
 *     Author: He Junyan <junyan.he@intel.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public
 * License along with this library; if not, write to the0
 * Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "gstvabaseenc.h"

#include <gst/va/gstva.h>
#include <gst/va/vasurfaceimage.h>
#include <gst/va/gstvavideoformat.h>

#include "vacompat.h"
#include "gstvabase.h"
#include "gstvadisplay_priv.h"
#include "gstvabuffercopy.h"
#include "gstvapluginutils.h"

#define GST_CAT_DEFAULT gst_va_base_enc_debug
GST_DEBUG_CATEGORY_STATIC (GST_CAT_DEFAULT);

#define GST_FLOW_OUTPUT_NOT_READY GST_FLOW_CUSTOM_SUCCESS_2

struct _GstVaBaseEncPrivate
{
  GstVideoInfo sinkpad_info;
  GstBufferPool *raw_pool;
  /* Held so its memory cannot be recycled while a later input is
   * compared against it. */
  GstBuffer *last_input;
};

enum
{
  PROP_DEVICE_PATH = 1,
  N_PROPERTIES
};

static GParamSpec *properties[N_PROPERTIES];

/**
 * GstVaBaseEnc:
 *
 * A base class implementation for VA-API Encoders.
 *
 * Since: 1.22
 */
/* *INDENT-OFF* */
#define gst_va_base_enc_parent_class parent_class
G_DEFINE_ABSTRACT_TYPE_WITH_CODE (GstVaBaseEnc, gst_va_base_enc,
    GST_TYPE_VIDEO_ENCODER, G_ADD_PRIVATE (GstVaBaseEnc)
    GST_DEBUG_CATEGORY_INIT (gst_va_base_enc_debug,
        "vabaseenc", 0, "vabaseenc element"););
/* *INDENT-ON* */

static void
gst_va_base_enc_reset_state_default (GstVaBaseEnc * base)
{
  base->frame_duration = GST_CLOCK_TIME_NONE;

  base->width = 0;
  base->height = 0;
  base->profile = VAProfileNone;
  base->rt_format = 0;
  base->codedbuf_size = 0;
  base->preferred_output_delay = 0;
  base->min_buffers = 1;
  g_atomic_int_set (&base->reconf, FALSE);
  g_atomic_int_set (&base->rc_reconf, FALSE);
  g_atomic_int_set (&base->scene_change, FALSE);
  gst_clear_buffer (&base->priv->last_input);
}

static void
_flush_all_frames (GstVaBaseEnc * base)
{
  gst_clear_buffer (&base->priv->last_input);

  g_queue_clear_full (&base->reorder_list,
      (GDestroyNotify) gst_video_codec_frame_unref);
  g_queue_clear_full (&base->output_list,
      (GDestroyNotify) gst_video_codec_frame_unref);
  g_queue_clear_full (&base->ref_list,
      (GDestroyNotify) gst_video_codec_frame_unref);
}

static gboolean
gst_va_base_enc_open (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstVaBaseEncClass *klass = GST_VA_BASE_ENC_GET_CLASS (venc);
  gboolean ret = FALSE;

  if (!gst_va_ensure_element_data (venc, klass->render_device_path,
          &base->display))
    return FALSE;

  g_object_notify (G_OBJECT (base), "device-path");

  if (!g_atomic_pointer_get (&base->encoder)) {
    GstVaEncoder *va_encoder;

    va_encoder = gst_va_encoder_new (base->display, klass->codec,
        klass->entrypoint);
    if (va_encoder)
      ret = TRUE;

    gst_object_replace ((GstObject **) (&base->encoder),
        (GstObject *) va_encoder);
    gst_clear_object (&va_encoder);
  } else {
    ret = TRUE;
  }

  return ret;
}

static gboolean
gst_va_base_enc_start (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  gst_va_base_enc_reset_state (base);

  base->input_state = NULL;

  return TRUE;
}

static gboolean
gst_va_base_enc_close (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  gst_clear_object (&base->encoder);
  gst_clear_object (&base->display);

  return TRUE;
}

static void
_release_all_frames (GstVaBaseEnc * base)
{
  GstVideoEncoder *venc = GST_VIDEO_ENCODER (base);
  GList *frames, *l;

  frames = gst_video_encoder_get_frames (venc);
  for (l = frames; l; l = l->next)
    gst_video_encoder_release_frame (venc, (GstVideoCodecFrame *) l->data);
  g_list_free_full (frames, (GDestroyNotify) gst_video_codec_frame_unref);
}

static gboolean
gst_va_base_enc_stop (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  _flush_all_frames (base);
  _release_all_frames (base);

  if (!gst_va_encoder_close (base->encoder)) {
    GST_ERROR_OBJECT (base, "Failed to close the VA encoder");
    return FALSE;
  }

  if (base->priv->raw_pool)
    gst_buffer_pool_set_active (base->priv->raw_pool, FALSE);
  gst_clear_object (&base->priv->raw_pool);

  if (base->input_state)
    gst_video_codec_state_unref (base->input_state);

  return TRUE;
}

static GstCaps *
gst_va_base_enc_get_caps (GstVideoEncoder * venc, GstCaps * filter)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstCaps *caps = NULL, *tmp;

  if (base->encoder)
    caps = gst_va_encoder_get_sinkpad_caps (base->encoder);

  if (caps) {
    if (filter) {
      tmp = gst_caps_intersect_full (filter, caps, GST_CAPS_INTERSECT_FIRST);
      gst_caps_unref (caps);
      caps = tmp;
    }
  } else {
    caps = gst_video_encoder_proxy_getcaps (venc, NULL, filter);
  }

  GST_LOG_OBJECT (base, "Returning caps %" GST_PTR_FORMAT, caps);
  return caps;
}

static GstBufferPool *
_get_sinkpad_pool (GstElement * element, gpointer data)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (element);
  GstVaBaseEncClass *klass = GST_VA_BASE_ENC_GET_CLASS (element);
  GstAllocator *allocator;
  GstAllocationParams params = { 0, };
  guint usage_hint;
  GArray *surface_formats = NULL;
  GstCaps *caps = NULL;

  if (base->priv->raw_pool)
    return base->priv->raw_pool;

  g_assert (base->input_state);
  caps = gst_caps_copy (base->input_state->caps);

  if (!gst_va_base_convert_caps_to_va (caps)) {
    GST_ERROR_OBJECT (base, "Invalid caps %" GST_PTR_FORMAT, caps);
    gst_caps_unref (caps);
    return NULL;
  }

  gst_allocation_params_init (&params);

  surface_formats = gst_va_encoder_get_surface_formats (base->encoder);

  allocator = gst_va_allocator_new (base->display, surface_formats);

  usage_hint = va_get_surface_usage_hint (klass->entrypoint, GST_PAD_SINK);

  base->priv->raw_pool = gst_va_pool_new_with_config (caps, 1, 0, usage_hint,
      GST_VA_FEATURE_AUTO, allocator, &params);
  gst_clear_caps (&caps);

  if (!base->priv->raw_pool) {
    gst_object_unref (allocator);
    return NULL;
  }

  gst_va_allocator_get_format (allocator, &base->priv->sinkpad_info, NULL,
      NULL);

  gst_object_unref (allocator);

  if (!gst_buffer_pool_set_active (base->priv->raw_pool, TRUE)) {
    GST_WARNING_OBJECT (base, "Failed to activate sinkpad pool");
    return NULL;
  }

  return base->priv->raw_pool;
}

static GstFlowReturn
gst_va_base_enc_import_input_buffer (GstVaBaseEnc * base,
    GstBuffer * inbuf, GstBuffer ** buf)
{
  GstVaBufferImporter importer = {
    .element = GST_ELEMENT_CAST (base),
#ifndef GST_DISABLE_GST_DEBUG
    .debug_category = GST_CAT_DEFAULT,
#endif
    .display = base->display,
    .entrypoint = GST_VA_BASE_ENC_ENTRYPOINT (base),
    .in_drm_info = &base->in_drm_info,
    .sinkpad_info = &base->priv->sinkpad_info,
    .get_sinkpad_pool = _get_sinkpad_pool,
  };

  g_return_val_if_fail (GST_IS_VA_BASE_ENC (base), GST_FLOW_ERROR);

  return gst_va_buffer_importer_import (&importer, inbuf, buf);
}

guint
gst_va_base_enc_adjust_coded_buffer_size (GstVaBaseEnc * base,
    guint codedbuf_size, guint32 rc_ctrl_mode, guint bitrate_bits)
{
  guint64 want = 0;

  /* Underflow is not allowed in CBR mode, so the driver may pad
   * every frame up to the per-frame budget (bitrate/framerate).
   * We double that budget to ensure safety. */
  if (rc_ctrl_mode == VA_RC_CBR && bitrate_bits > 0) {
    gint fps_n = GST_VIDEO_INFO_FPS_N (&base->in_info);
    gint fps_d = GST_VIDEO_INFO_FPS_D (&base->in_info);

    /* variable or unknown framerate, assume a default bitrate */
    if (fps_n <= 0 || fps_d <= 0) {
      fps_n = 30;
      fps_d = 1;
    }

    want = 2 * (gst_util_uint64_scale (bitrate_bits, fps_d, fps_n) / 8);
    if (codedbuf_size < want) {
      codedbuf_size = MIN (want, (guint64) G_MAXINT);
      GST_INFO_OBJECT (base, "Raise codedbuf size to %u", codedbuf_size);
    }
  }

  return codedbuf_size;
}

/* We can not fully trust the segment information reported by the driver.
 * Some buggy driver may set seg->buf or seg->buf+seg->size outside of our
 * coded_buffer and cause crash.
 * Our check policy is making sure each seg->buf and seg->buf+seg->size
 * inside base_addr to base_addr+codedbuf_size, where most of the time
 * base_addr is the address of the first seg->buf in seg_list.
 */
static guint
gst_va_base_enc_get_segment_safe_size (GstVaBaseEnc * base,
    const guint8 * base_addr, VACodedBufferSegment * seg, gboolean * corrupt)
{
  const guint8 *buf = seg->buf;

  if (!seg->size)
    return seg->size;

  if (seg->status & VA_CODED_BUF_STATUS_BAD_BITSTREAM) {
    GST_WARNING_OBJECT (base, "coded buffer segment flagged as corrupt by the "
        "driver (status %#x)", seg->status);
    *corrupt = TRUE;
    seg->size = 0;
    return 0;
  }

  if (seg->status & VA_CODED_BUF_STATUS_SLICE_OVERFLOW_MASK) {
    GST_WARNING_OBJECT (base, "coded buffer segment flagged as overflow by the "
        "driver (status %#x)", seg->status);
    *corrupt = TRUE;
  }

  if (!buf || buf < base_addr || buf >= base_addr + base->codedbuf_size) {
    GST_WARNING_OBJECT (base, "coded buffer segment start at (%p, %u bytes) is "
        "out of range", buf, seg->size);
    *corrupt = TRUE;
    seg->size = 0;
    return 0;
  }

  /* clamp the reported size to what remains inside the mapping */
  if (buf + seg->size > base_addr + base->codedbuf_size) {
    GST_WARNING_OBJECT (base, "coded buffer segment (%p, %u bytes) overflows, "
        "clamp it", buf, seg->size);
    *corrupt = TRUE;

    seg->size = base->codedbuf_size - (guint) (buf - base_addr);
  }

  return seg->size;
}

static gboolean
gst_va_base_enc_map_coded_buffer (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, VACodedBufferSegment ** seg_list)
{
  VASurfaceID surface;
  VACodedBufferSegment *segs = NULL;

  surface = gst_va_encode_picture_get_raw_surface (picture);
  /* Wait for encoding to finish */
  if (!va_sync_surface (base->display, surface))
    return FALSE;

  if (!va_map_buffer (base->display, picture->coded_buffer,
          GST_MAP_READ, (gpointer *) & segs))
    return FALSE;

  if (!segs) {
    va_unmap_buffer (base->display, picture->coded_buffer);
    GST_WARNING_OBJECT (base, "coded buffer has no segment list");
    return FALSE;
  }

  *seg_list = segs;
  return TRUE;
}

static gboolean
gst_va_base_enc_map_and_measure_coded_buffer (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, VACodedBufferSegment ** seg_list,
    guint * coded_size)
{
  const guint8 *base_addr;
  VACodedBufferSegment *seg;

  if (!gst_va_base_enc_map_coded_buffer (base, picture, seg_list))
    return FALSE;

  base_addr = (*seg_list)->buf;
  *coded_size = 0;
  for (seg = *seg_list; seg; seg = seg->next)
    *coded_size += gst_va_base_enc_get_segment_safe_size (base, base_addr, seg,
        &picture->corrupt);

  return TRUE;
}

static guint
gst_va_base_enc_copy_coded_segments (VACodedBufferSegment * seg_list,
    const guint8 * prefix_data, guint prefix_data_len, guint8 * dst)
{
  VACodedBufferSegment *seg;
  guint offset = 0;

  if (prefix_data) {
    g_assert (prefix_data_len > 0);
    memcpy (dst, prefix_data, prefix_data_len);
    offset = prefix_data_len;
  }

  for (seg = seg_list; seg; seg = seg->next) {
    gst_va_buffer_copy (dst + offset, seg->buf, seg->size);
    offset += seg->size;
  }

  return offset;
}

GstBuffer *
gst_va_base_enc_create_output_buffer (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, const guint8 * prefix_data,
    guint prefix_data_len)
{
  guint coded_size;
  GstBuffer *buf = NULL;
  GstMapInfo info;
  VACodedBufferSegment *seg_list = NULL;

  if (!gst_va_base_enc_map_and_measure_coded_buffer (base, picture, &seg_list,
          &coded_size))
    return NULL;

  buf = gst_video_encoder_allocate_output_buffer (GST_VIDEO_ENCODER_CAST (base),
      coded_size + prefix_data_len);
  if (!buf) {
    va_unmap_buffer (base->display, picture->coded_buffer);
    GST_ERROR_OBJECT (base, "Failed to allocate output buffer, size %d",
        coded_size);
    return NULL;
  }

  if (!gst_buffer_map (buf, &info, GST_MAP_WRITE)) {
    gst_clear_buffer (&buf);
    va_unmap_buffer (base->display, picture->coded_buffer);
    GST_ERROR_OBJECT (base, "Failed to map output buffer");
    return NULL;
  }

  gst_va_base_enc_copy_coded_segments (seg_list, prefix_data, prefix_data_len,
      info.data);
  gst_buffer_unmap (buf, &info);

  va_unmap_buffer (base->display, picture->coded_buffer);
  picture->coded_read = TRUE;

  return buf;
}

/* Return 0 means error and -1 means not enough data. */
gint
gst_va_base_enc_copy_output_data (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint8 * data, gint size)
{
  guint coded_size;
  VACodedBufferSegment *seg_list = NULL;
  gint ret_sz = 0;

  if (!gst_va_base_enc_map_and_measure_coded_buffer (base, picture, &seg_list,
          &coded_size))
    return 0;

  if (coded_size > size) {
    GST_DEBUG_OBJECT (base, "Not enough space for coded data");
    ret_sz = -1;
    goto out;
  }

  ret_sz = gst_va_base_enc_copy_coded_segments (seg_list, NULL, 0, data);

out:
  va_unmap_buffer (base->display, picture->coded_buffer);
  if (ret_sz > 0)
    picture->coded_read = TRUE;
  return ret_sz;
}

static GstAllocator *
_allocator_from_caps (GstVaBaseEnc * base, GstCaps * caps)
{
  GstAllocator *allocator = NULL;

  if (gst_video_is_dma_drm_caps (caps)) {
    allocator = gst_va_dmabuf_allocator_new (base->display);
  } else {
    GArray *surface_formats =
        gst_va_encoder_get_surface_formats (base->encoder);
    allocator = gst_va_allocator_new (base->display, surface_formats);
  }

  return allocator;
}

static gboolean
gst_va_base_enc_propose_allocation (GstVideoEncoder * venc, GstQuery * query)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstAllocator *allocator = NULL;
  GstAllocationParams params = { 0, };
  GstBufferPool *pool;
  GstCaps *caps;
  gboolean need_pool = FALSE;
  guint size = 0, usage_hint;
  guint min_buffers = base->min_buffers;

  gst_query_parse_allocation (query, &caps, &need_pool);
  if (!caps)
    return FALSE;

  usage_hint = va_get_surface_usage_hint (GST_VA_BASE_ENC_ENTRYPOINT (base),
      GST_PAD_SINK);

  gst_allocation_params_init (&params);

  if (!(allocator = _allocator_from_caps (base, caps)))
    return FALSE;

  /* Testing showed that we need at least 3 buffers for good performance */
  min_buffers = MAX (min_buffers, 3);
  if (base->detect_repeats)
    min_buffers += 1;

  pool = gst_va_pool_new_with_config (caps, min_buffers, 0, usage_hint,
      GST_VA_FEATURE_AUTO, allocator, &params);
  if (!pool) {
    gst_object_unref (allocator);
    goto config_failed;
  }

  if (!gst_va_pool_get_buffer_size (pool, &size))
    goto config_failed;

  gst_query_add_allocation_param (query, allocator, &params);
  gst_query_add_allocation_pool (query, pool, size, min_buffers, 0);

  GST_DEBUG_OBJECT (base,
      "proposing %" GST_PTR_FORMAT " with allocator %" GST_PTR_FORMAT,
      pool, allocator);

  gst_object_unref (allocator);
  gst_object_unref (pool);

  gst_query_add_allocation_meta (query, GST_VIDEO_META_API_TYPE, NULL);

  return TRUE;

  /* ERRORS */
config_failed:
  {
    GST_ERROR_OBJECT (base, "failed to set config");
    return FALSE;
  }
}

static GstFlowReturn
_push_buffer_to_downstream (GstVaBaseEnc * base, GstVideoCodecFrame * frame)
{
  GstVaBaseEncClass *base_class = GST_VA_BASE_ENC_GET_CLASS (base);
  GstFlowReturn ret;
  gboolean complete = TRUE;

  if (!base_class->prepare_output (base, frame, &complete)) {
    GST_ERROR_OBJECT (base, "Failed to prepare output");
    goto error;
  }

  if (frame->output_buffer) {
    GstVaEncFrame *enc_frame = gst_va_get_enc_frame (frame);

    if (enc_frame && enc_frame->picture && enc_frame->picture->corrupt) {
      GST_WARNING_OBJECT (base, "corrupt coded data in frame %u",
          frame->system_frame_number);
      GST_BUFFER_FLAG_SET (frame->output_buffer, GST_BUFFER_FLAG_CORRUPTED);
    }

    GST_LOG_OBJECT (base, "Push to downstream: frame system_frame_number: %u,"
        " pts: %" GST_TIME_FORMAT ", dts: %" GST_TIME_FORMAT
        " duration: %" GST_TIME_FORMAT ", buffer size: %" G_GSIZE_FORMAT,
        frame->system_frame_number, GST_TIME_ARGS (frame->pts),
        GST_TIME_ARGS (frame->dts), GST_TIME_ARGS (frame->duration),
        gst_buffer_get_size (frame->output_buffer));
  }

  if (complete) {
    ret = gst_video_encoder_finish_frame (GST_VIDEO_ENCODER (base), frame);
  } else {
    /* Allow to output later and no data here. */
    g_assert (!frame->output_buffer);
    ret = GST_FLOW_OK;
  }

  return ret;

error:
  gst_clear_buffer (&frame->output_buffer);
  gst_video_encoder_finish_frame (GST_VIDEO_ENCODER (base), frame);

  return GST_FLOW_ERROR;
}

static GstFlowReturn
_push_out_one_buffer (GstVaBaseEnc * base)
{
  GstVideoCodecFrame *frame_out;
  GstFlowReturn ret;
  guint32 system_frame_number;

  frame_out = g_queue_pop_head (&base->output_list);
  gst_video_codec_frame_unref (frame_out);

  system_frame_number = frame_out->system_frame_number;

  ret = _push_buffer_to_downstream (base, frame_out);

  if (ret != GST_FLOW_OK) {
    GST_DEBUG_OBJECT (base, "fails to push one buffer, system_frame_number "
        "%u: %s", system_frame_number, gst_flow_get_name (ret));
  }

  return ret;
}

static GstFlowReturn
_try_to_push_out_one_buffer (GstVaBaseEnc * base)
{
  GstVideoCodecFrame *frame_out;
  GstVaEncFrame *frame_enc;
  VASurfaceID surface;
  gboolean ready;

  frame_out = g_queue_peek_head (&base->output_list);
  if (frame_out == NULL)
    return GST_FLOW_OUTPUT_NOT_READY;

  frame_enc = gst_va_get_enc_frame (frame_out);

  /* Skip frames carry no VA encode picture and are immediately ready. */
  if (!frame_enc->picture)
    return _push_out_one_buffer (base);

  surface = gst_va_encode_picture_get_reconstruct_surface (frame_enc->picture);

  ready = va_check_surface_has_status (base->display, surface, VASurfaceReady);

  GST_LOG_OBJECT (base, "Output of system_frame_number %u is %s",
      frame_out->system_frame_number, ready ? "ready" : "not ready");

  if (!ready)
    return GST_FLOW_OUTPUT_NOT_READY;

  return _push_out_one_buffer (base);
}

static GstFlowReturn
gst_va_base_enc_drain (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstVaBaseEncClass *base_class = GST_VA_BASE_ENC_GET_CLASS (base);
  GstFlowReturn ret = GST_FLOW_OK;
  GstVideoCodecFrame *frame_enc = NULL;
  gboolean is_last = FALSE;

  GST_DEBUG_OBJECT (base, "Encoder is draining");

  /* Kickout all cached frames */
  if (!base_class->reorder_frame (base, NULL, TRUE, &frame_enc)) {
    ret = GST_FLOW_ERROR;
    goto error_and_purge_all;
  }

  while (frame_enc) {
    is_last = FALSE;

    if (g_queue_is_empty (&base->reorder_list))
      is_last = TRUE;

    ret = base_class->encode_frame (base, frame_enc, is_last);
    if (ret != GST_FLOW_OK)
      goto error_and_purge_all;

    frame_enc = NULL;

    ret = _push_out_one_buffer (base);
    if (ret != GST_FLOW_OK)
      goto error_and_purge_all;

    if (!base_class->reorder_frame (base, NULL, TRUE, &frame_enc)) {
      ret = GST_FLOW_ERROR;
      goto error_and_purge_all;
    }
  }

  g_assert (g_queue_is_empty (&base->reorder_list));

  /* Output all frames. */
  while (!g_queue_is_empty (&base->output_list)) {
    ret = _push_out_one_buffer (base);
    if (ret != GST_FLOW_OK)
      goto error_and_purge_all;
  }

  /* Also clear the reference list. */
  g_queue_clear_full (&base->ref_list,
      (GDestroyNotify) gst_video_codec_frame_unref);

  gst_vec_deque_clear (base->dts_queue);

  return GST_FLOW_OK;

error_and_purge_all:
  if (frame_enc) {
    gst_clear_buffer (&frame_enc->output_buffer);
    gst_video_encoder_finish_frame (venc, frame_enc);
  }

  if (!g_queue_is_empty (&base->output_list)) {
    GST_WARNING_OBJECT (base, "Still %d frame in the output list"
        " after drain", g_queue_get_length (&base->output_list));
    while (!g_queue_is_empty (&base->output_list)) {
      frame_enc = g_queue_pop_head (&base->output_list);
      gst_video_codec_frame_unref (frame_enc);
      gst_clear_buffer (&frame_enc->output_buffer);
      gst_video_encoder_finish_frame (venc, frame_enc);
    }
  }

  if (!g_queue_is_empty (&base->reorder_list)) {
    GST_WARNING_OBJECT (base, "Still %d frame in the reorder list"
        " after drain", g_queue_get_length (&base->reorder_list));
    while (!g_queue_is_empty (&base->reorder_list)) {
      frame_enc = g_queue_pop_head (&base->reorder_list);
      gst_video_codec_frame_unref (frame_enc);
      gst_clear_buffer (&frame_enc->output_buffer);
      gst_video_encoder_finish_frame (venc, frame_enc);
    }
  }

  /* Also clear the reference list. */
  g_queue_clear_full (&base->ref_list,
      (GDestroyNotify) gst_video_codec_frame_unref);

  gst_vec_deque_clear (base->dts_queue);

  return ret;
}

static gboolean
gst_va_base_enc_reset (GstVaBaseEnc * base)
{
  GstVaBaseEncClass *base_class = GST_VA_BASE_ENC_GET_CLASS (base);

  GST_DEBUG_OBJECT (base, "Reconfiguration");
  if (gst_va_base_enc_drain (GST_VIDEO_ENCODER (base)) != GST_FLOW_OK)
    return FALSE;

  if (!base_class->reconfig (base)) {
    GST_ERROR_OBJECT (base, "Error at reconfiguration error");
    return FALSE;
  }

  return TRUE;
}

/* A repeated frame reaches the encoder as a new buffer sharing the
 * previous one's memory: videorate duplicates that way, and so does a
 * compositor that reuses an unchanged output. Holding the last input
 * keeps its memory from being recycled into a different picture, so
 * equal memory means equal content. */
static gboolean
_input_repeats_last (GstVaBaseEnc * base, GstBuffer * input)
{
  GstBuffer *last;

  if (!base->detect_repeats) {
    gst_clear_buffer (&base->priv->last_input);
    return FALSE;
  }

  last = base->priv->last_input;
  gboolean repeat = FALSE;
  guint i, n;

  n = gst_buffer_n_memory (input);
  if (last && n > 0 && n == gst_buffer_n_memory (last)) {
    repeat = TRUE;
    for (i = 0; i < n && repeat; i++) {
      repeat = gst_buffer_peek_memory (input, i) ==
          gst_buffer_peek_memory (last, i);
    }
  }

  gst_buffer_replace (&base->priv->last_input, input);

  return repeat;
}

static GstFlowReturn
gst_va_base_enc_handle_frame (GstVideoEncoder * venc,
    GstVideoCodecFrame * frame)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstVaBaseEncClass *base_class = GST_VA_BASE_ENC_GET_CLASS (base);
  GstFlowReturn ret;
  GstBuffer *in_buf = NULL;
  GstVideoCodecFrame *frame_encode = NULL;
  gboolean repeat;

  GST_LOG_OBJECT (venc,
      "handle frame id %u, dts %" GST_TIME_FORMAT ", pts %" GST_TIME_FORMAT,
      frame->system_frame_number,
      GST_TIME_ARGS (GST_BUFFER_DTS (frame->input_buffer)),
      GST_TIME_ARGS (GST_BUFFER_PTS (frame->input_buffer)));

  if (g_atomic_int_compare_and_exchange (&base->reconf, TRUE, FALSE)) {
    g_atomic_int_set (&base->rc_reconf, FALSE);
    if (!gst_va_base_enc_reset (base)) {
      gst_video_encoder_finish_frame (venc, frame);
      return GST_FLOW_ERROR;
    }
  } else if (g_atomic_int_compare_and_exchange (&base->rc_reconf, TRUE, FALSE)) {
    if (!base_class->reconfig_rate_control
        || !base_class->reconfig_rate_control (base)) {
      GST_DEBUG_OBJECT (base, "Rate control change needs a full reconfig");
      if (!gst_va_base_enc_reset (base)) {
        gst_video_encoder_finish_frame (venc, frame);
        return GST_FLOW_ERROR;
      }
    }
  }

  repeat = _input_repeats_last (base, frame->input_buffer);

  ret = gst_va_base_enc_import_input_buffer (base,
      frame->input_buffer, &in_buf);
  if (ret != GST_FLOW_OK)
    goto error_buffer_invalid;

  gst_buffer_replace (&frame->input_buffer, in_buf);
  gst_clear_buffer (&in_buf);

  if (!base_class->new_frame (base, frame))
    goto error_new_frame;

  ((GstVaEncFrame *) gst_va_get_enc_frame (frame))->repeat = repeat;

  if (!base_class->reorder_frame (base, frame, FALSE, &frame_encode))
    goto error_reorder;

  /* pass it to reorder list and we should not use it again. */
  frame = NULL;

  if (frame_encode) {
    while (frame_encode) {
      ret = base_class->encode_frame (base, frame_encode, FALSE);
      if (ret != GST_FLOW_OK)
        goto error_encode;

      while (ret == GST_FLOW_OK && g_queue_get_length (&base->output_list) >
          base->preferred_output_delay)
        ret = _push_out_one_buffer (base);

      if (ret != GST_FLOW_OK)
        goto bail;

      /* Try to push out all ready frames. */
      do {
        ret = _try_to_push_out_one_buffer (base);
      } while (ret == GST_FLOW_OK);
      if (ret == GST_FLOW_OUTPUT_NOT_READY)
        ret = GST_FLOW_OK;
      if (ret != GST_FLOW_OK)
        goto bail;

      frame_encode = NULL;
      if (!base_class->reorder_frame (base, NULL, FALSE, &frame_encode))
        goto error_reorder;
    }
  } else {
    /* Try to push out all ready frames. */
    do {
      ret = _try_to_push_out_one_buffer (base);
    } while (ret == GST_FLOW_OK);
    if (ret == GST_FLOW_OUTPUT_NOT_READY)
      ret = GST_FLOW_OK;
    if (ret != GST_FLOW_OK)
      goto bail;
  }

  return ret;

error_buffer_invalid:
  {
    GST_ELEMENT_ERROR (venc, STREAM, ENCODE,
        ("Failed to import the input frame: %s.", gst_flow_get_name (ret)),
        (NULL));
    gst_clear_buffer (&in_buf);
    gst_clear_buffer (&frame->output_buffer);
    gst_video_encoder_finish_frame (venc, frame);
    return ret;
  }
error_new_frame:
  {
    GST_ELEMENT_ERROR (venc, STREAM, ENCODE,
        ("Failed to create the input frame."), (NULL));
    gst_clear_buffer (&frame->output_buffer);
    gst_video_encoder_finish_frame (venc, frame);
    return GST_FLOW_ERROR;
  }
error_reorder:
  {
    GST_ELEMENT_ERROR (venc, STREAM, ENCODE,
        ("Failed to reorder the input frame."), (NULL));
    if (frame) {
      gst_clear_buffer (&frame->output_buffer);
      gst_video_encoder_finish_frame (venc, frame);
    }
    return GST_FLOW_ERROR;
  }
error_encode:
  {
    GST_ELEMENT_ERROR (venc, STREAM, ENCODE,
        ("Failed to encode the frame %s.", gst_flow_get_name (ret)), (NULL));
    gst_clear_buffer (&frame_encode->output_buffer);
    gst_video_encoder_finish_frame (venc, frame_encode);
    return ret;
  }
bail:
  return ret;
}

static GstFlowReturn
gst_va_base_enc_finish (GstVideoEncoder * venc)
{
  return gst_va_base_enc_drain (venc);
}

static gboolean
gst_va_base_enc_set_format (GstVideoEncoder * venc, GstVideoCodecState * state)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  GstQuery *query;

  g_return_val_if_fail (state->caps != NULL, FALSE);

  if (!gst_video_is_dma_drm_caps (state->caps)) {
    gst_video_info_dma_drm_init (&base->in_drm_info);
    base->in_info = state->info;
  } else {
    GstVideoInfo info;

    if (!gst_video_info_dma_drm_from_caps (&base->in_drm_info, state->caps))
      return FALSE;
    if (!gst_va_dma_drm_info_to_video_info (&base->in_drm_info, &info))
      return FALSE;
    base->in_info = info;
  }

  if (base->input_state)
    gst_video_codec_state_unref (base->input_state);
  base->input_state = gst_video_codec_state_ref (state);

  /* in case live streaming, we should run on low-latency mode */
  base->is_live = FALSE;
  query = gst_query_new_latency ();
  if (gst_pad_peer_query (GST_VIDEO_ENCODER_SINK_PAD (venc), query))
    gst_query_parse_latency (query, &base->is_live, NULL, NULL);
  gst_query_unref (query);

  if (!gst_va_base_enc_reset (base))
    return FALSE;

  /* Sub class should open the encoder if reconfig succeeds. */
  return gst_va_encoder_is_open (base->encoder);
}

static gboolean
gst_va_base_enc_flush (GstVideoEncoder * venc)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  _flush_all_frames (GST_VA_BASE_ENC (venc));

  gst_vec_deque_clear (base->dts_queue);

  return TRUE;
}

static gboolean
_query_context (GstVaBaseEnc * base, GstQuery * query)
{
  GstVaDisplay *display = NULL;
  gboolean ret;

  gst_object_replace ((GstObject **) & display, (GstObject *) base->display);
  ret = gst_va_handle_context_query (GST_ELEMENT_CAST (base), query, display);
  gst_clear_object (&display);

  return ret;
}

static gboolean
gst_va_base_enc_src_query (GstVideoEncoder * venc, GstQuery * query)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);
  gboolean ret = FALSE;

  switch (GST_QUERY_TYPE (query)) {
    case GST_QUERY_CONTEXT:{
      ret = _query_context (base, query);
      break;
    }
    case GST_QUERY_CAPS:{
      GstCaps *caps = NULL, *tmp, *filter = NULL;
      GstVaEncoder *va_encoder = NULL;
      gboolean fixed_caps;

      gst_object_replace ((GstObject **) & va_encoder,
          (GstObject *) base->encoder);

      gst_query_parse_caps (query, &filter);

      fixed_caps = GST_PAD_IS_FIXED_CAPS (GST_VIDEO_ENCODER_SRC_PAD (venc));

      if (!fixed_caps && va_encoder)
        caps = gst_va_encoder_get_srcpad_caps (va_encoder);

      gst_clear_object (&va_encoder);

      if (caps) {
        if (filter) {
          tmp = gst_caps_intersect_full (filter, caps,
              GST_CAPS_INTERSECT_FIRST);
          gst_caps_unref (caps);
          caps = tmp;
        }

        GST_LOG_OBJECT (base, "Returning caps %" GST_PTR_FORMAT, caps);
        gst_query_set_caps_result (query, caps);
        gst_caps_unref (caps);
        ret = TRUE;
        break;
      }
    }
      /* FALLTHROUGH */
    default:
      ret = GST_VIDEO_ENCODER_CLASS (parent_class)->src_query (venc, query);
      break;
  }

  return ret;
}

/* An application that switches what it feeds the encoder says so with a
 * custom upstream event, which arrives on the application's thread. */
static gboolean
gst_va_base_enc_src_event (GstVideoEncoder * venc, GstEvent * event)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  if (GST_EVENT_TYPE (event) == GST_EVENT_CUSTOM_UPSTREAM
      && gst_event_has_name (event, "bbs-scene-change")) {
    GST_DEBUG_OBJECT (base, "Scene change announced");
    g_atomic_int_set (&base->scene_change, TRUE);
    gst_event_unref (event);
    return TRUE;
  }

  return GST_VIDEO_ENCODER_CLASS (parent_class)->src_event (venc, event);
}

static gboolean
gst_va_base_enc_sink_query (GstVideoEncoder * venc, GstQuery * query)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (venc);

  if (GST_QUERY_TYPE (query) == GST_QUERY_CONTEXT)
    return _query_context (base, query);

  return GST_VIDEO_ENCODER_CLASS (parent_class)->sink_query (venc, query);
}

static void
gst_va_base_enc_set_context (GstElement * element, GstContext * context)
{
  GstVaDisplay *old_display, *new_display;
  GstVaBaseEnc *base = GST_VA_BASE_ENC (element);
  GstVaBaseEncClass *klass = GST_VA_BASE_ENC_GET_CLASS (base);
  gboolean ret;

  old_display = base->display ? gst_object_ref (base->display) : NULL;

  ret = gst_va_handle_set_context (element, context, klass->render_device_path,
      &base->display);

  new_display = base->display ? gst_object_ref (base->display) : NULL;

  if (!ret || (old_display && new_display && old_display != new_display
          && base->encoder)) {
    GST_WARNING_OBJECT (element, "Can't replace VA display while operating");
  }

  gst_clear_object (&old_display);
  gst_clear_object (&new_display);

  GST_ELEMENT_CLASS (parent_class)->set_context (element, context);
}

static void
gst_va_base_enc_get_property (GObject * object, guint prop_id,
    GValue * value, GParamSpec * pspec)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (object);
  GstVaBaseEncClass *klass = GST_VA_BASE_ENC_GET_CLASS (base);

  switch (prop_id) {
    case PROP_DEVICE_PATH:{
      if (!base->display)
        g_value_set_string (value, klass->render_device_path);
      else if (GST_IS_VA_DISPLAY_PLATFORM (base->display))
        g_object_get_property (G_OBJECT (base->display), "path", value);
      else
        g_value_set_string (value, NULL);

      break;
    }
    default:
      G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
  }
}

static void
gst_va_base_enc_init (GstVaBaseEnc * self)
{
  g_queue_init (&self->reorder_list);
  g_queue_init (&self->ref_list);
  g_queue_init (&self->output_list);
  gst_video_info_init (&self->in_info);
  self->min_buffers = 1;

  self->dts_queue = gst_vec_deque_new_for_struct (sizeof (GstClockTime), 8);

  self->priv = gst_va_base_enc_get_instance_private (self);
}

static void
gst_va_base_enc_dispose (GObject * object)
{
  GstVaBaseEnc *base = GST_VA_BASE_ENC (object);

  _flush_all_frames (GST_VA_BASE_ENC (object));
  gst_va_base_enc_close (GST_VIDEO_ENCODER (object));
  g_clear_pointer (&base->dts_queue, gst_vec_deque_free);

  G_OBJECT_CLASS (parent_class)->dispose (object);
}

void
gst_va_base_enc_class_init (GstVaBaseEncClass * klass)
{
  GObjectClass *gobject_class = G_OBJECT_CLASS (klass);
  GstElementClass *element_class = GST_ELEMENT_CLASS (klass);
  GstVideoEncoderClass *encoder_class = GST_VIDEO_ENCODER_CLASS (klass);

  gobject_class->get_property = gst_va_base_enc_get_property;
  gobject_class->dispose = gst_va_base_enc_dispose;

  element_class->set_context = GST_DEBUG_FUNCPTR (gst_va_base_enc_set_context);

  encoder_class->open = GST_DEBUG_FUNCPTR (gst_va_base_enc_open);
  encoder_class->close = GST_DEBUG_FUNCPTR (gst_va_base_enc_close);
  encoder_class->start = GST_DEBUG_FUNCPTR (gst_va_base_enc_start);
  encoder_class->stop = GST_DEBUG_FUNCPTR (gst_va_base_enc_stop);
  encoder_class->getcaps = GST_DEBUG_FUNCPTR (gst_va_base_enc_get_caps);
  encoder_class->src_event = GST_DEBUG_FUNCPTR (gst_va_base_enc_src_event);
  encoder_class->src_query = GST_DEBUG_FUNCPTR (gst_va_base_enc_src_query);
  encoder_class->sink_query = GST_DEBUG_FUNCPTR (gst_va_base_enc_sink_query);
  encoder_class->propose_allocation =
      GST_DEBUG_FUNCPTR (gst_va_base_enc_propose_allocation);
  encoder_class->handle_frame =
      GST_DEBUG_FUNCPTR (gst_va_base_enc_handle_frame);
  encoder_class->set_format = GST_DEBUG_FUNCPTR (gst_va_base_enc_set_format);
  encoder_class->finish = GST_DEBUG_FUNCPTR (gst_va_base_enc_finish);
  encoder_class->flush = GST_DEBUG_FUNCPTR (gst_va_base_enc_flush);

  klass->reset_state = GST_DEBUG_FUNCPTR (gst_va_base_enc_reset_state_default);

  /**
   * GstVaBaseEnc:device-path:
   *
   * It shows the DRM device path used for the VA operation, if any.
   */
  properties[PROP_DEVICE_PATH] = g_param_spec_string ("device-path",
      "Device Path", GST_VA_DEVICE_PATH_PROP_DESC, NULL,
      GST_PARAM_DOC_SHOW_DEFAULT | G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

  g_object_class_install_properties (gobject_class, N_PROPERTIES, properties);

  gst_type_mark_as_plugin_api (GST_TYPE_VA_BASE_ENC, 0);
  gst_type_mark_as_plugin_api (GST_TYPE_VA_INTRA_REFRESH_TYPE, 0);
}

/*********************** Helper Functions ****************************/
gboolean
gst_va_base_enc_add_rate_control_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint32 rc_mode,
    guint max_bitrate_bits, guint target_percentage,
    guint32 qp_i, guint32 min_qp, guint32 max_qp, guint32 mbbrc)
{
  uint32_t window_size;
  struct VAEncMiscParameterRateControlWrap
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterRateControl rate_control;
  } rate_control;

  if (rc_mode == VA_RC_NONE || rc_mode == VA_RC_CQP)
    return TRUE;

  window_size = rc_mode == VA_RC_VBR ? max_bitrate_bits / 2 : max_bitrate_bits;

  /* *INDENT-OFF* */
  rate_control = (struct VAEncMiscParameterRateControlWrap) {
    .type = VAEncMiscParameterTypeRateControl,
    .rate_control = {
      .bits_per_second = max_bitrate_bits,
      .target_percentage = target_percentage,
      .window_size = window_size,
      .min_qp = min_qp,
      .max_qp = max_qp,
      .rc_flags.bits.mb_rate_control = mbbrc,
    },
  };
  /* *INDENT-ON* */

  if (rc_mode == VA_RC_ICQ) {
    rate_control.rate_control.ICQ_quality_factor = qp_i;
  } else if (rc_mode == VA_RC_QVBR) {
    rate_control.rate_control.quality_factor = qp_i;
  } else {
    rate_control.rate_control.initial_qp = qp_i;
  }

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &rate_control, sizeof (rate_control))) {
    GST_ERROR_OBJECT (base, "Failed to create the race control parameter");
    return FALSE;
  }

  return TRUE;
}

gboolean
gst_va_base_enc_add_quality_level_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint target_usage)
{
  /* *INDENT-OFF* */
  struct
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterBufferQualityLevel ql;
  } quality_level = {
    .type = VAEncMiscParameterTypeQualityLevel,
    .ql.quality_level = target_usage,
  };
  /* *INDENT-ON* */

  if (target_usage == 0)
    return TRUE;

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &quality_level,
          sizeof (quality_level))) {
    GST_ERROR_OBJECT (base, "Failed to create the quality level parameter");
    return FALSE;
  }

  return TRUE;
}

static guint
_count_bits (guint64 v)
{
  guint n = 0;

  for (; v; v &= v - 1)
    n++;

  return n;
}

/* The hardware rate control never sees a skip picture, so with half the
 * input repeated it would still budget each coded frame for the full
 * input rate and code the stream at half its bitrate, starving exactly
 * the frames that carry the picture. Budget for the rate actually coded:
 * the input rate divided by a small integer measured over the last
 * second or so. A divisor that is too high lets the coded frames
 * overshoot, so going back towards the full rate reacts within a few
 * frames, while going the other way waits for a full window. Every change
 * resets the driver's BRC (bResetBRC), hence the coarse steps and a fresh
 * window after each one. */
#define SKIP_WINDOW 60
#define SKIP_ATTACK_WINDOW 8
#define MAX_FPS_DIVISOR 4

void
gst_va_coded_rate_reset (GstVaCodedRate * rate)
{
  rate->history = 0;
  rate->history_len = 0;
  rate->divisor = 1;
}

/**
 * gst_va_coded_rate_push:
 * @rate: the tracker
 * @skipped: whether the frame was coded as a skip picture
 *
 * Records one frame and recomputes the divisor of the input rate the
 * rate control should budget for.
 *
 * Returns: %TRUE when the divisor changed and the new frame rate has to
 * reach the driver.
 */
gboolean
gst_va_coded_rate_push (GstVaCodedRate * rate, gboolean skipped)
{
  guint64 window_mask = (G_GUINT64_CONSTANT (1) << SKIP_WINDOW) - 1;
  guint64 attack_mask = (G_GUINT64_CONSTANT (1) << SKIP_ATTACK_WINDOW) - 1;
  guint coded, divisor = rate->divisor;

  rate->history = (rate->history << 1) | (skipped ? 1 : 0);
  if (rate->history_len < 64)
    rate->history_len++;

  if (divisor > 1 && rate->history_len >= SKIP_ATTACK_WINDOW
      && _count_bits (rate->history & attack_mask) * divisor <
      (divisor - 1) * SKIP_ATTACK_WINDOW / 2) {
    /* Far fewer repeats lately than the divisor assumes. */
    divisor = 1;
  } else if (rate->history_len >= SKIP_WINDOW) {
    coded = SKIP_WINDOW - _count_bits (rate->history & window_mask);
    divisor = coded ? (SKIP_WINDOW + coded / 2) / coded : MAX_FPS_DIVISOR;
    divisor = CLAMP (divisor, 1, MAX_FPS_DIVISOR);
  }

  if (divisor == rate->divisor)
    return FALSE;

  rate->divisor = divisor;
  /* Judge the new budget on frames coded under it only, or the window
   * that just triggered the change would undo it. */
  rate->history_len = 0;
  return TRUE;
}

gboolean
gst_va_base_enc_add_frame_rate_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture)
{
  return gst_va_base_enc_add_frame_rate_parameter_divided (base, picture, 1);
}

/* The frame rate the rate control budgets for, the input rate divided by
 * @divisor: an encoder that codes only every n-th input frame on the
 * hardware tells the driver so, or it would spend the per-frame budget of
 * the full rate on each coded frame. */
gboolean
gst_va_base_enc_add_frame_rate_parameter_divided (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint divisor)
{
  /* *INDENT-OFF* */
  struct
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterFrameRate fr;
  } framerate = {
    .type = VAEncMiscParameterTypeFrameRate,
    /* denominator = framerate >> 16 & 0xffff;
     * numerator   = framerate & 0xffff; */
    .fr.framerate =
        (GST_VIDEO_INFO_FPS_N (&base->in_info) & 0xffff) |
        (((GST_VIDEO_INFO_FPS_D (&base->in_info) * MAX (divisor, 1)) & 0xffff)
            << 16)
  };
  /* *INDENT-ON* */

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &framerate, sizeof (framerate))) {
    GST_ERROR_OBJECT (base, "Failed to create the frame rate parameter");
    return FALSE;
  }

  return TRUE;
}

gboolean
gst_va_base_enc_add_hrd_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint32 rc_mode, guint cpb_length_bits)
{
  /* *INDENT-OFF* */
  struct
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterHRD hrd;
  } hrd = {
    .type = VAEncMiscParameterTypeHRD,
    .hrd = {
      .buffer_size = cpb_length_bits,
      .initial_buffer_fullness = cpb_length_bits / 2,
    },
  };
  /* *INDENT-ON* */

  if (rc_mode == VA_RC_NONE || rc_mode == VA_RC_CQP ||
      rc_mode == VA_RC_VCM || rc_mode == VA_RC_ICQ)
    return TRUE;

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &hrd, sizeof (hrd))) {
    GST_ERROR_OBJECT (base, "Failed to create the HRD parameter");
    return FALSE;
  }

  return TRUE;
}

gboolean
gst_va_base_enc_add_trellis_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, gboolean use_trellis)
{
  /* *INDENT-OFF* */
  struct
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterQuantization tr;
  } trellis = {
    .type = VAEncMiscParameterTypeQuantization,
    .tr.quantization_flags.bits = {
       .disable_trellis = !use_trellis,
       .enable_trellis_I = use_trellis,
       .enable_trellis_B = use_trellis,
       .enable_trellis_P = use_trellis,
    },
  };
  /* *INDENT-ON* */

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &trellis, sizeof (trellis))) {
    GST_ERROR_OBJECT (base, "Failed to create the trellis parameter");
    return FALSE;
  }

  return TRUE;
}

/* Returns TRUE once for every announced scene change. */
gboolean
gst_va_base_enc_take_scene_change (GstVaBaseEnc * base)
{
  return g_atomic_int_compare_and_exchange (&base->scene_change, TRUE, FALSE);
}

/* The driver takes the refresh as part of the picture state, which it
 * clears when it parses the picture parameters (iHD does), so this has
 * to follow the picture parameter buffer, and has to come with every
 * picture that refreshes. */
gboolean
gst_va_base_enc_add_intra_refresh_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint32 mode, guint16 location,
    guint16 size, gint8 qp_delta)
{
  /* *INDENT-OFF* */
  struct
  {
    VAEncMiscParameterType type;
    VAEncMiscParameterRIR rir;
  } rir = {
    .type = VAEncMiscParameterTypeRIR,
    .rir.rir_flags.value = mode,
    .rir.intra_insertion_location = location,
    .rir.intra_insert_size = size,
    /* Unsigned in VA, a signed delta to the drivers. */
    .rir.qp_delta_for_inserted_intra = (guint8) qp_delta,
  };
  /* *INDENT-ON* */

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, &rir, sizeof (rir))) {
    GST_ERROR_OBJECT (base, "Failed to create the intra refresh parameter");
    return FALSE;
  }

  return TRUE;
}

/* Like the intra refresh, the regions are picture state: they have to
 * follow the picture parameters of every picture they apply to. The
 * driver reads @regions when the picture is encoded, so they have to stay
 * valid until then. */
gboolean
gst_va_base_enc_add_roi_parameter (GstVaBaseEnc * base,
    GstVaEncodePicture * picture, VAEncROI * regions, guint num_regions)
{
  /* *INDENT-OFF* */
  VAEncMiscParameterBufferROI roi = {
    .num_roi = num_regions,
    .max_delta_qp = GST_VA_ROI_MAX_DELTA,
    .min_delta_qp = GST_VA_ROI_MIN_DELTA,
    .roi = regions,
    .roi_flags.bits.roi_value_is_qp_delta = 1,
  };
  /* *INDENT-ON* */
  VAEncMiscParameterType type = VAEncMiscParameterTypeROI;
  const gsize offset = G_STRUCT_OFFSET (VAEncMiscParameterBuffer, data);
  guint8 param[sizeof (VAEncMiscParameterBuffer) + sizeof (roi)] = { 0, };

  /* The driver reads the parameter right behind the type. In a struct of
   * the two, as the other parameters use, the pointer in this one would
   * make the compiler pad, and the driver would see no regions. */
  memcpy (param, &type, sizeof (type));
  memcpy (param + offset, &roi, sizeof (roi));

  if (!gst_va_encoder_add_param (base->encoder, picture,
          VAEncMiscParameterBufferType, param, offset + sizeof (roi))) {
    GST_ERROR_OBJECT (base, "Failed to create the ROI parameter");
    return FALSE;
  }

  return TRUE;
}

/* iHD clips the QP of a region to this. A delta that stops here makes
 * the driver and the caller agree on the QP. */
#define ROI_MIN_QP 10

static gboolean
_parse_roi_region (const gchar * str, GstVaRoiRegion * region)
{
  gchar **fields = g_strsplit (str, ",", -1);
  gint64 values[5];
  gboolean ret = FALSE;
  guint i;

  if (g_strv_length (fields) != G_N_ELEMENTS (values))
    goto out;

  for (i = 0; i < G_N_ELEMENTS (values); i++) {
    gboolean is_delta = (i == 4);

    if (!g_ascii_string_to_signed (g_strstrip (fields[i]), 10,
            is_delta ? -51 : 0, is_delta ? 51 : G_MAXUINT16, &values[i], NULL))
      goto out;
  }

  if (values[2] == 0 || values[3] == 0)
    goto out;

  region->x = values[0];
  region->y = values[1];
  region->w = values[2];
  region->h = values[3];
  region->delta = values[4];
  ret = TRUE;

out:
  g_strfreev (fields);
  return ret;
}

/* @str is "x,y,w,h,delta;...", or NULL for none. Called with the object
 * lock of @object. A string that does not parse changes nothing. */
void
gst_va_roi_set_string (GstVaRoi * roi, GstObject * object, const gchar * str)
{
  GstVaRoiRegion regions[GST_VA_ROI_MAX_REGIONS];
  gchar **entries = g_strsplit (str ? str : "", ";", -1);
  guint i, num = 0;

  for (i = 0; entries[i]; i++) {
    if (*g_strstrip (entries[i]) == '\0')
      continue;

    if (num == GST_VA_ROI_MAX_REGIONS) {
      GST_WARNING_OBJECT (object, "Only the first %u roi-regions are used",
          GST_VA_ROI_MAX_REGIONS);
      break;
    }

    if (!_parse_roi_region (entries[i], &regions[num])) {
      GST_WARNING_OBJECT (object, "Ignoring roi-regions \"%s\": \"%s\" is not "
          "x,y,w,h,delta", str, entries[i]);
      goto out;
    }
    num++;
  }

  memcpy (roi->regions, regions, num * sizeof (GstVaRoiRegion));
  roi->num_regions = num;

out:
  g_strfreev (entries);
}

/* Called with the object lock. */
gchar *
gst_va_roi_to_string (GstVaRoi * roi)
{
  GString *str;
  guint i;

  if (roi->num_regions == 0)
    return NULL;

  str = g_string_new (NULL);
  for (i = 0; i < roi->num_regions; i++) {
    const GstVaRoiRegion *r = &roi->regions[i];

    g_string_append_printf (str, "%s%u,%u,%u,%u,%d", i > 0 ? ";" : "",
        r->x, r->y, r->w, r->h, r->delta);
  }

  return g_string_free (str, FALSE);
}

/* At a reconfig, with what the driver takes for the new stream. */
void
gst_va_roi_reset (GstVaRoi * roi, guint max_regions)
{
  roi->max_regions = MIN (max_regions, GST_VA_ROI_MAX_REGIONS);
  roi->warned = FALSE;
}

/* Hands the regions to the driver, grown to blocks of @align pixels, a
 * power of two, and clipped to the coded picture. @qp is the QP of the
 * picture when the driver runs CQP, or -1. Without the regions the picture
 * is still a good picture, so nothing here but a failure to create the
 * buffer is an error. */
gboolean
gst_va_roi_add (GstVaRoi * roi, GstVaBaseEnc * base,
    GstVaEncodePicture * picture, guint width, guint height, guint align,
    gint qp, gboolean intra_refresh)
{
  GstVaRoiRegion regions[GST_VA_ROI_MAX_REGIONS];
  guint i, num, num_roi = 0;
  gint min_delta = GST_VA_ROI_MIN_DELTA, max_delta = GST_VA_ROI_MAX_DELTA;

  GST_OBJECT_LOCK (base);
  num = roi->num_regions;
  memcpy (regions, roi->regions, num * sizeof (GstVaRoiRegion));
  GST_OBJECT_UNLOCK (base);

  if (num == 0)
    return TRUE;

  /* The refresh stripe is a region with a QP delta of its own. */
  if (roi->max_regions == 0 || intra_refresh) {
    if (!roi->warned) {
      GST_WARNING_OBJECT (base, "Ignoring roi-regions: %s", intra_refresh ?
          "not possible with intra refresh" : "not supported by the driver");
      roi->warned = TRUE;
    }
    return TRUE;
  }

  if (qp >= 0) {
    min_delta = CLAMP (ROI_MIN_QP - qp, min_delta, 0);
    max_delta = MIN (max_delta, 51 - qp);
  }

  for (i = 0; i < num && num_roi < roi->max_regions; i++) {
    const GstVaRoiRegion *r = &regions[i];
    guint left, top, right, bottom;

    if (r->x >= width || r->y >= height)
      continue;

    left = GST_ROUND_DOWN_N (r->x, align);
    top = GST_ROUND_DOWN_N (r->y, align);
    right = MIN (GST_ROUND_UP_N (r->x + r->w, align), width);
    bottom = MIN (GST_ROUND_UP_N (r->y + r->h, align), height);

    /* *INDENT-OFF* */
    roi->va_regions[num_roi++] = (VAEncROI) {
      .roi_rectangle.x = left,
      .roi_rectangle.y = top,
      .roi_rectangle.width = right - left,
      .roi_rectangle.height = bottom - top,
      .roi_value = CLAMP (r->delta, min_delta, max_delta),
    };
    /* *INDENT-ON* */
  }

  if (i < num && !roi->warned) {
    GST_WARNING_OBJECT (base, "The driver takes %u regions, ignoring the rest "
        "of roi-regions", roi->max_regions);
    roi->warned = TRUE;
  }

  if (num_roi == 0)
    return TRUE;

  return gst_va_base_enc_add_roi_parameter (base, picture, roi->va_regions,
      num_roi);
}

/* The values and nicks of the msdk encoders' intra-refresh-type, for the
 * modes VA has. */
GType
gst_va_intra_refresh_type_get_type (void)
{
  static gsize type = 0;
  static const GEnumValue values[] = {
    {VA_ENC_INTRA_REFRESH_NONE, "No (default)", "no"},
    {VA_ENC_INTRA_REFRESH_ROLLING_COLUMN, "Vertical", "vertical"},
    {VA_ENC_INTRA_REFRESH_ROLLING_ROW, "Horizontal", "horizontal"},
    {0, NULL, NULL},
  };

  if (g_once_init_enter (&type)) {
    const GType _type =
        g_enum_register_static ("GstVaIntraRefreshType", values);
    g_once_init_leave (&type, _type);
  }
  return type;
}

/* Sets up @ir for the stream the encoder was just configured for, with
 * @width_units and @height_units the size of the picture in the driver's
 * refresh units. Returns FALSE when there is no refresh, because none
 * was asked for or because the driver cannot do @mode. */
gboolean
gst_va_intra_refresh_setup (GstVaIntraRefresh * ir, GstVaBaseEnc * base,
    guint32 mode, guint cycle_size, guint cycle_dist, gint qp_delta,
    guint width_units, guint height_units)
{
  guint32 modes;

  memset (ir, 0, sizeof (*ir));

  if (mode == VA_ENC_INTRA_REFRESH_NONE)
    return FALSE;

  modes = gst_va_display_get_intra_refresh (base->display, base->profile,
      GST_VA_BASE_ENC_ENTRYPOINT (base));
  if (!(modes & mode)) {
    GST_WARNING_OBJECT (base, "The driver has no %s rolling intra refresh "
        "(supported: 0x%x), intra refresh disabled",
        mode == VA_ENC_INTRA_REFRESH_ROLLING_COLUMN ? "vertical" : "horizontal",
        modes);
    return FALSE;
  }

  ir->units = mode == VA_ENC_INTRA_REFRESH_ROLLING_COLUMN ?
      width_units : height_units;
  if (ir->units == 0)
    return FALSE;

  /* About a second by default, as the default key-int-max. */
  if (cycle_size == 0) {
    cycle_size = (GST_VIDEO_INFO_FPS_N (&base->in_info)
        + GST_VIDEO_INFO_FPS_D (&base->in_info) - 1)
        / GST_VIDEO_INFO_FPS_D (&base->in_info);
  }

  /* Every picture of a cycle refreshes at least one unit. A picture that
   * refreshes nothing would break the cycle for iHD, which bounds what
   * the refreshed region of a picture predicts from by the region its
   * reference refreshed, and only records that for a picture that
   * carries a refresh. */
  if (cycle_size > ir->units) {
    GST_INFO_OBJECT (base, "Intra refresh cycle of %u pictures is longer "
        "than the %u units to refresh, lowering it", cycle_size, ir->units);
  }
  ir->cycle_size = MIN (MAX (cycle_size, 2), ir->units);
  ir->period = MAX (cycle_dist, ir->cycle_size);
  ir->qp_delta = qp_delta;
  ir->mode = mode;

  GST_INFO_OBJECT (base, "Rolling intra refresh: %s, %u units in %u P "
      "pictures, one cycle every %u P pictures, QP delta %d",
      mode == VA_ENC_INTRA_REFRESH_ROLLING_COLUMN ? "vertical" : "horizontal",
      ir->units, ir->cycle_size, ir->period, ir->qp_delta);

  return TRUE;
}

/* The refresh cleans the picture only if each picture predicts from the
 * last one, which the refresh cleaned up to where the new stripe starts.
 * iHD rejects the refresh on an H.265 B picture that is not low delay,
 * so B pictures carry none, and more than one reference lets the first
 * pictures of a cycle predict from the pictures of the cycle before,
 * where a loss may not be cleaned yet. */
void
gst_va_intra_refresh_check_gop (GstVaIntraRefresh * ir, GstVaBaseEnc * base,
    guint num_bframes, guint num_refs)
{
  if (!ir->mode)
    return;

  if (num_bframes > 0) {
    GST_WARNING_OBJECT (base, "Intra refresh with B frames: B pictures "
        "refresh nothing and can carry a loss past a refreshed region, use "
        "b-frames=0");
  }

  if (num_refs > 1) {
    GST_WARNING_OBJECT (base, "Intra refresh with %u reference frames: a "
        "loss can outlive the next refresh cycle, use ref-frames=1", num_refs);
  }
}

/* For a P picture the hardware codes, after its picture parameters.
 * The stripes of a cycle split the units evenly, so the cycle takes
 * exactly cycle_size pictures. iHD hands the H.264 size to VDEnc as the
 * size minus one, so there each stripe is a macroblock wider than asked:
 * stripes overlap by one, and still cover every unit. */
gboolean
gst_va_intra_refresh_add (GstVaIntraRefresh * ir, GstVaBaseEnc * base,
    GstVaEncodePicture * picture)
{
  guint start, end;

  if (!ir->mode)
    return TRUE;

  if (ir->index < ir->cycle_size) {
    start = ir->index * ir->units / ir->cycle_size;
    end = (ir->index + 1) * ir->units / ir->cycle_size;
    g_assert (end > start);

    if (!gst_va_base_enc_add_intra_refresh_parameter (base, picture,
            ir->mode, start, end - start, ir->qp_delta))
      return FALSE;
  }

  ir->index = (ir->index + 1) % ir->period;
  return TRUE;
}

/* An I picture is clean as a whole, the next cycle starts after it. */
void
gst_va_intra_refresh_restart (GstVaIntraRefresh * ir)
{
  ir->index = 0;
}

/* Whether the next P picture refreshes the first stripe of a cycle: the
 * picture a decoder can start from, or recover from a loss at, without
 * waiting for an IDR. */
gboolean
gst_va_intra_refresh_cycle_starts (const GstVaIntraRefresh * ir)
{
  return ir->mode && ir->index == 0;
}

/* The smallest cpb-size, in kbits, that is not taken as a mistake and
 * replaced by the default. An I picture costs several average pictures,
 * so without intra refresh the CPB is kept at half a second or more.
 * With rolling intra refresh the P pictures share the intra cost evenly
 * and I pictures come only at key-int-max, so a CPB of a few pictures
 * holds the stream, which is what keeps the latency of a link low; those
 * rare I pictures are squeezed into it at a coarse QP. Less than one
 * picture's share of the bitrate holds no picture. The application rate
 * control takes the CPB as its buffer, see PREDICTION_MARGIN in
 * gstvaratecontrol.c. */
guint
gst_va_base_enc_min_cpb_size (GstVaBaseEnc * base, guint max_bitrate,
    gboolean intra_refresh)
{
  if (!intra_refresh)
    return max_bitrate / 2;

  return gst_util_uint64_scale_int_ceil (max_bitrate,
      GST_VIDEO_INFO_FPS_D (&base->in_info),
      GST_VIDEO_INFO_FPS_N (&base->in_info));
}

void
gst_va_base_enc_add_codec_tag (GstVaBaseEnc * base, const gchar * codec_name)
{
  GstVideoEncoder *venc = GST_VIDEO_ENCODER (base);
  GstTagList *tags = gst_tag_list_new_empty ();
  const gchar *encoder_name;
  guint bitrate = 0;

  if (g_object_class_find_property (G_OBJECT_GET_CLASS (base), "bitrate"))
    g_object_get (venc, "bitrate", &bitrate, NULL);

  if (bitrate > 0)
    gst_tag_list_add (tags, GST_TAG_MERGE_REPLACE, GST_TAG_NOMINAL_BITRATE,
        bitrate, NULL);

  if ((encoder_name =
          gst_element_class_get_metadata (GST_ELEMENT_GET_CLASS (venc),
              GST_ELEMENT_METADATA_LONGNAME)))
    gst_tag_list_add (tags, GST_TAG_MERGE_REPLACE, GST_TAG_ENCODER,
        encoder_name, NULL);

  gst_tag_list_add (tags, GST_TAG_MERGE_REPLACE, GST_TAG_CODEC, codec_name,
      NULL);

  gst_video_encoder_merge_tags (venc, tags, GST_TAG_MERGE_REPLACE);
  gst_tag_list_unref (tags);
}

void
gst_va_base_enc_push_dts (GstVaBaseEnc * base,
    GstVideoCodecFrame * frame, guint max_reorder_num)
{
  /* We need to manually insert max_reorder_num slots before the
     first frame to ensure DTS never bigger than PTS. */
  if (gst_vec_deque_get_length (base->dts_queue) == 0 && max_reorder_num > 0) {
    GstClockTime dts_diff = 0, dts;

    if (GST_CLOCK_TIME_IS_VALID (frame->duration))
      dts_diff = frame->duration;

    if (GST_CLOCK_TIME_IS_VALID (base->frame_duration))
      dts_diff = MAX (base->frame_duration, dts_diff);

    while (max_reorder_num > 0) {
      if (GST_CLOCK_TIME_IS_VALID (frame->pts)) {
        dts = frame->pts - dts_diff * max_reorder_num;
      } else {
        dts = frame->pts;
      }

      gst_vec_deque_push_tail_struct (base->dts_queue, &dts);
      max_reorder_num--;
    }
  }

  gst_vec_deque_push_tail_struct (base->dts_queue, &frame->pts);
}

GstClockTime
gst_va_base_enc_pop_dts (GstVaBaseEnc * base)
{
  GstClockTime dts;

  g_return_val_if_fail (gst_vec_deque_get_length (base->dts_queue) > 0,
      GST_CLOCK_TIME_NONE);

  dts = *((GstClockTime *) gst_vec_deque_pop_head_struct (base->dts_queue));
  return dts;
}

void
gst_va_base_enc_reset_state (GstVaBaseEnc * base)
{
  GstVaBaseEncClass *klass = GST_VA_BASE_ENC_GET_CLASS (base);

  g_assert (klass->reset_state);
  klass->reset_state (base);
}

/* *INDENT-OFF* */
#define UPDATE_PROPERTY                         \
  GST_OBJECT_LOCK (base);                       \
  if (*old_val == new_val) {                    \
    GST_OBJECT_UNLOCK (base);                   \
    return;                                     \
  }                                             \
  *old_val = new_val;                                                   \
  GST_OBJECT_UNLOCK (base);                                             \
  if (pspec)                                                            \
    g_object_notify_by_pspec (G_OBJECT (base), pspec);                  \

void
gst_va_base_enc_update_property_uint (GstVaBaseEnc * base, guint32 * old_val,
    guint32 new_val, GParamSpec * pspec)
{
  UPDATE_PROPERTY
}

void
gst_va_base_enc_update_property_bool (GstVaBaseEnc * base, gboolean * old_val,
    gboolean new_val, GParamSpec * pspec)
{
  UPDATE_PROPERTY
}

#undef UPDATE_PROPERTY
/* *INDENT-ON* */
