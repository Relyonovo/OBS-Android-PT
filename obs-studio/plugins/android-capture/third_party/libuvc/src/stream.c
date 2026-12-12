/*********************************************************************
* Software License Agreement (BSD License)
*
*  Copyright (C) 2010-2012 Ken Tossell
*  All rights reserved.
*
*  Redistribution and use in source and binary forms, with or without
*  modification, are permitted provided that the following conditions
*  are met:
*
*   * Redistributions of source code must retain the above copyright
*     notice, this list of conditions and the following disclaimer.
*   * Redistributions in binary form must reproduce the above
*     copyright notice, this list of conditions and the following
*     disclaimer in the documentation and/or other materials provided
*     with the distribution.
*   * Neither the name of the author nor other contributors may be
*     used to endorse or promote products derived from this software
*     without specific prior written permission.
*
*  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
*  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
*  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
*  FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
*  COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
*  INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
*  BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
*  LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
*  CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
*  LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
*  ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
*  POSSIBILITY OF SUCH DAMAGE.
*********************************************************************/
/**
 * @defgroup streaming Streaming control functions
 * @brief Tools for creating, managing and consuming video streams
 */

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"
#include "errno.h"

#ifdef _MSC_VER

#define DELTA_EPOCH_IN_MICROSECS  116444736000000000Ui64

// gettimeofday - get time of day for Windows;
// A gettimeofday implementation for Microsoft Windows;
// Public domain code, author "ponnada";
int gettimeofday(struct timeval *tv, struct timezone *tz)
{
    FILETIME ft;
    unsigned __int64 tmpres = 0;
    static int tzflag = 0;
    if (NULL != tv)
    {
        GetSystemTimeAsFileTime(&ft);
        tmpres |= ft.dwHighDateTime;
        tmpres <<= 32;
        tmpres |= ft.dwLowDateTime;
        tmpres /= 10;
        tmpres -= DELTA_EPOCH_IN_MICROSECS;
        tv->tv_sec = (long)(tmpres / 1000000UL);
        tv->tv_usec = (long)(tmpres % 1000000UL);
    }
    return 0;
}
#endif // _MSC_VER
uvc_frame_desc_t *uvc_find_frame_desc_stream(uvc_stream_handle_t *strmh,
    uint16_t format_id, uint16_t frame_id);
uvc_frame_desc_t *uvc_find_frame_desc(uvc_device_handle_t *devh,
    uint16_t format_id, uint16_t frame_id);
void *_uvc_user_caller(void *arg);
void _uvc_populate_frame(uvc_stream_handle_t *strmh);

static uvc_streaming_interface_t *_uvc_get_stream_if(uvc_device_handle_t *devh, int interface_idx);
static uvc_stream_handle_t *_uvc_get_stream_by_interface(uvc_device_handle_t *devh, int interface_idx);

struct format_table_entry {
  enum uvc_frame_format format;
  uint8_t abstract_fmt;
  uint8_t guid[16];
  int children_count;
  enum uvc_frame_format *children;
};

struct format_table_entry *_get_format_entry(enum uvc_frame_format format) {
  #define ABS_FMT(_fmt, _num, ...) \
    case _fmt: { \
    static enum uvc_frame_format _fmt##_children[] = __VA_ARGS__; \
    static struct format_table_entry _fmt##_entry = { \
      _fmt, 0, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, _num, _fmt##_children }; \
    return &_fmt##_entry; }

  #define FMT(_fmt, ...) \
    case _fmt: { \
    static struct format_table_entry _fmt##_entry = { \
      _fmt, 0, __VA_ARGS__, 0, NULL }; \
    return &_fmt##_entry; }

  switch(format) {
    /* Define new formats here */
    ABS_FMT(UVC_FRAME_FORMAT_ANY, 2,
      {UVC_FRAME_FORMAT_UNCOMPRESSED, UVC_FRAME_FORMAT_COMPRESSED})

    ABS_FMT(UVC_FRAME_FORMAT_UNCOMPRESSED, 16,
      {UVC_FRAME_FORMAT_YUYV, UVC_FRAME_FORMAT_UYVY, UVC_FRAME_FORMAT_GRAY8,
       UVC_FRAME_FORMAT_GRAY16, UVC_FRAME_FORMAT_NV12, UVC_FRAME_FORMAT_P010,
       UVC_FRAME_FORMAT_BGR, UVC_FRAME_FORMAT_RGB,
       UVC_FRAME_FORMAT_I420, UVC_FRAME_FORMAT_NV21,
       UVC_FRAME_FORMAT_YV12, UVC_FRAME_FORMAT_YVYU, UVC_FRAME_FORMAT_HDYC,
       UVC_FRAME_FORMAT_BGRX, UVC_FRAME_FORMAT_BGRA, UVC_FRAME_FORMAT_RGBA})
    FMT(UVC_FRAME_FORMAT_YUYV,
      {'Y',  'U',  'Y',  '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_UYVY,
      {'U',  'Y',  'V',  'Y', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_YVYU,
      {'Y',  'V',  'Y',  'U', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_HDYC,
      {'H',  'D',  'Y',  'C', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_GRAY8,
      {'Y',  '8',  '0',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_GRAY16,
      {'Y',  '1',  '6',  ' ', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_NV12,
      {'N',  'V',  '1',  '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_P010,
      {'P',  '0',  '1',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_I420,
      {'I',  '4',  '2',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_YV12,
      {'Y',  'V',  '1',  '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_NV21,
      {'N',  'V',  '2',  '1', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BGR,
      {0x7d, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70})
    FMT(UVC_FRAME_FORMAT_RGB,
        {0x7e, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70})
    FMT(UVC_FRAME_FORMAT_BGRX,
      {'B',  'G',  'R',  '4', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BGRA,
      {0xc0, 0x9a, 0x3c, 0x77, 0x74, 0x32, 0xd0, 0x11, 0xb7, 0x24, 0x00, 0xaa, 0x00, 0x6c, 0x1a, 0x01})
    FMT(UVC_FRAME_FORMAT_RGBA,
      {'R',  'G',  'B',  '4', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BY8,
      {'B',  'Y',  '8',  ' ', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BA81,
      {'B',  'A',  '8',  '1', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SGRBG8,
      {'G',  'R',  'B',  'G', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SGBRG8,
      {'G',  'B',  'R',  'G', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SRGGB8,
      {'R',  'G',  'G',  'B', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SBGGR8,
      {'B',  'G',  'G',  'R', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    ABS_FMT(UVC_FRAME_FORMAT_COMPRESSED, 3,
      {UVC_FRAME_FORMAT_MJPEG, UVC_FRAME_FORMAT_H264, UVC_FRAME_FORMAT_HEVC})
    FMT(UVC_FRAME_FORMAT_MJPEG,
      {'M',  'J',  'P',  'G'})
    FMT(UVC_FRAME_FORMAT_H264,
      {'H',  '2',  '6',  '4', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_HEVC,
      {'H',  'E',  'V',  'C', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})

    default:
      return NULL;
  }

  #undef ABS_FMT
  #undef FMT
}

/** Look up the frame format matching a UVC format GUID.
 * @ingroup streaming
 *
 * @param guid 16-byte format GUID, as found in a format descriptor
 * @return The matching frame format, or UVC_FRAME_FORMAT_UNKNOWN if the GUID
 * is not one libuvc knows about
 */
enum uvc_frame_format uvc_frame_format_for_guid(uint8_t guid[16]) {
  static const uint8_t uvc_suffix[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                         0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71};
  struct format_table_entry *format;
  enum uvc_frame_format fmt;

  if (!guid)
    return UVC_FRAME_FORMAT_UNKNOWN;

  for (fmt = 0; fmt < UVC_FRAME_FORMAT_COUNT; ++fmt) {
    format = _get_format_entry(fmt);
    if (!format || format->abstract_fmt || format->children_count > 0)
      continue;
    if (!memcmp(format->guid, guid, 16))
      return format->format;
  }

  /* Common FourCC aliases for UVC devices sharing the standard UVC GUID suffix */
  if (!memcmp(guid + 4, uvc_suffix, 12)) {
    if (!memcmp(guid, "IYUV", 4))
      return UVC_FRAME_FORMAT_I420;
    if (!memcmp(guid, "Y8  ", 4) || !memcmp(guid, "GREY", 4))
      return UVC_FRAME_FORMAT_GRAY8;
    if (!memcmp(guid, "h264", 4) || !memcmp(guid, "AVC1", 4))
      return UVC_FRAME_FORMAT_H264;
    if (!memcmp(guid, "H265", 4) || !memcmp(guid, "h265", 4) || !memcmp(guid, "HVC1", 4))
      return UVC_FRAME_FORMAT_HEVC;
    if (!memcmp(guid, "BGRA", 4))
      return UVC_FRAME_FORMAT_BGRA;
    if (!memcmp(guid, "RGBA", 4))
      return UVC_FRAME_FORMAT_RGBA;
    if (!memcmp(guid, "BGR3", 4))
      return UVC_FRAME_FORMAT_BGR;
    if (!memcmp(guid, "RGB3", 4))
      return UVC_FRAME_FORMAT_RGB;
  }

  return UVC_FRAME_FORMAT_UNKNOWN;
}

/** Resolve the concrete frame format for a UVC format descriptor,
 * disambiguating MEDIASUBTYPE_RGB32 (32-bit BGRX vs 24-bit RGB). */
enum uvc_frame_format uvc_frame_format_for_desc(const uvc_format_desc_t *desc) {
  static const uint8_t guid_rgb32[16] = {0x7e, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11,
                                         0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70};
  if (!desc)
    return UVC_FRAME_FORMAT_UNKNOWN;
  if (desc->bDescriptorSubtype == UVC_VS_FORMAT_MJPEG)
    return UVC_FRAME_FORMAT_MJPEG;
  if (!memcmp(desc->guidFormat, guid_rgb32, 16)) {
    if (desc->bDescriptorSubtype == UVC_VS_FORMAT_UNCOMPRESSED && desc->bBitsPerPixel == 32)
      return UVC_FRAME_FORMAT_BGRX;
    return UVC_FRAME_FORMAT_RGB;
  }
  return uvc_frame_format_for_guid((uint8_t *)desc->guidFormat);
}

static uint8_t _uvc_frame_format_matches_format(enum uvc_frame_format requested,
                                                enum uvc_frame_format actual) {
  struct format_table_entry *format;
  int child_idx;

  if (actual == UVC_FRAME_FORMAT_UNKNOWN)
    return 0;
  if (requested == actual)
    return 1;

  format = _get_format_entry(requested);
  if (!format)
    return 0;

  for (child_idx = 0; child_idx < format->children_count; child_idx++) {
    if (_uvc_frame_format_matches_format(format->children[child_idx], actual))
      return 1;
  }

  return 0;
}

static uint8_t _uvc_frame_format_matches_desc(enum uvc_frame_format cf,
                                              const uvc_format_desc_t *desc) {
  return _uvc_frame_format_matches_format(cf, uvc_frame_format_for_desc(desc));
}

/** @internal
 * Run a streaming control query
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 * @param[in] probe Whether this is a probe query or a commit query
 * @param[in] req Query type
 */
uvc_error_t uvc_query_stream_ctrl(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uint8_t probe,
    enum uvc_req_code req) {
  uint8_t buf[48];
  size_t len;
  uvc_error_t err;

  memset(buf, 0, sizeof(buf));

  if (devh->info->ctrl_if.bcdUVC < 0x0110)
    len = 26;
  else if (devh->info->ctrl_if.bcdUVC < 0x0150)
    len = 34;
  else
    len = 48;

  /* prepare for a SET transfer */
  if (req == UVC_SET_CUR) {
    SHORT_TO_SW(ctrl->bmHint, buf);
    buf[2] = ctrl->bFormatIndex;
    buf[3] = ctrl->bFrameIndex;
    INT_TO_DW(ctrl->dwFrameInterval, buf + 4);
    SHORT_TO_SW(ctrl->wKeyFrameRate, buf + 8);
    SHORT_TO_SW(ctrl->wPFrameRate, buf + 10);
    SHORT_TO_SW(ctrl->wCompQuality, buf + 12);
    SHORT_TO_SW(ctrl->wCompWindowSize, buf + 14);
    SHORT_TO_SW(ctrl->wDelay, buf + 16);
    INT_TO_DW(ctrl->dwMaxVideoFrameSize, buf + 18);
    INT_TO_DW(ctrl->dwMaxPayloadTransferSize, buf + 22);

    if (len >= 34) {
      INT_TO_DW(ctrl->dwClockFrequency, buf + 26);
      buf[30] = ctrl->bmFramingInfo;
      buf[31] = ctrl->bPreferredVersion;
      buf[32] = ctrl->bMinVersion;
      buf[33] = ctrl->bMaxVersion;
      /** @todo support UVC 1.1 */
    }
  }

  /* do the transfer with bounded timeout so stalled EP0 never hangs OBS */
  err = libusb_control_transfer(
      devh->usb_devh,
      req == UVC_SET_CUR ? 0x21 : 0xA1,
      req,
      probe ? (UVC_VS_PROBE_CONTROL << 8) : (UVC_VS_COMMIT_CONTROL << 8),
      ctrl->bInterfaceNumber,
      buf, (uint16_t)len, LIBUVC_CTRL_TIMEOUT_MS
  );
  if (err < 0 && len > 26) {
    size_t fallback_len = (len == 48) ? 34 : 26;
    err = libusb_control_transfer(
        devh->usb_devh,
        req == UVC_SET_CUR ? 0x21 : 0xA1,
        req,
        probe ? (UVC_VS_PROBE_CONTROL << 8) : (UVC_VS_COMMIT_CONTROL << 8),
        ctrl->bInterfaceNumber,
        buf, (uint16_t)fallback_len, LIBUVC_CTRL_TIMEOUT_MS
    );
    if (err > 0)
      len = fallback_len;
  }

  if (err <= 0) {
    return err < 0 ? err : UVC_ERROR_IO;
  }

  /* now decode following a GET transfer */
  if (req != UVC_SET_CUR) {
    ctrl->bmHint = SW_TO_SHORT(buf);
    ctrl->bFormatIndex = buf[2];
    ctrl->bFrameIndex = buf[3];
    ctrl->dwFrameInterval = DW_TO_UINT32(buf + 4);
    ctrl->wKeyFrameRate = SW_TO_SHORT(buf + 8);
    ctrl->wPFrameRate = SW_TO_SHORT(buf + 10);
    ctrl->wCompQuality = SW_TO_SHORT(buf + 12);
    ctrl->wCompWindowSize = SW_TO_SHORT(buf + 14);
    ctrl->wDelay = SW_TO_SHORT(buf + 16);
    ctrl->dwMaxVideoFrameSize = DW_TO_UINT32(buf + 18);
    ctrl->dwMaxPayloadTransferSize = DW_TO_UINT32(buf + 22);

    if (len >= 34) {
      ctrl->dwClockFrequency = DW_TO_UINT32(buf + 26);
      ctrl->bmFramingInfo = buf[30];
      ctrl->bPreferredVersion = buf[31];
      ctrl->bMinVersion = buf[32];
      ctrl->bMaxVersion = buf[33];
      /** @todo support UVC 1.1 */
    }
    else
      ctrl->dwClockFrequency = devh->info->ctrl_if.dwClockFrequency;

    /* fix up block for cameras that fail to set dwMax* */
    if (ctrl->dwMaxVideoFrameSize == 0) {
      uvc_frame_desc_t *frame = uvc_find_frame_desc(devh, ctrl->bFormatIndex, ctrl->bFrameIndex);

      if (frame) {
        ctrl->dwMaxVideoFrameSize = frame->dwMaxVideoFrameBufferSize;
      }
    }
  }

  return UVC_SUCCESS;
}

/** @internal
 * Run a streaming control query
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 * @param[in] probe Whether this is a probe query or a commit query
 * @param[in] req Query type
 */
uvc_error_t uvc_query_still_ctrl(
  uvc_device_handle_t *devh,
  uvc_still_ctrl_t *still_ctrl,
  uint8_t probe,
  enum uvc_req_code req) {

  uint8_t buf[11];
  const size_t len = 11;
  uvc_error_t err;

  memset(buf, 0, sizeof(buf));

  if (req == UVC_SET_CUR) {
    /* prepare for a SET transfer */
    buf[0] = still_ctrl->bFormatIndex;
    buf[1] = still_ctrl->bFrameIndex;
    buf[2] = still_ctrl->bCompressionIndex;
    INT_TO_DW(still_ctrl->dwMaxVideoFrameSize, buf + 3);
    INT_TO_DW(still_ctrl->dwMaxPayloadTransferSize, buf + 7);
  }

  /* do the transfer */
  err = libusb_control_transfer(
      devh->usb_devh,
      req == UVC_SET_CUR ? 0x21 : 0xA1,
      req,
      probe ? (UVC_VS_STILL_PROBE_CONTROL << 8) : (UVC_VS_STILL_COMMIT_CONTROL << 8),
      still_ctrl->bInterfaceNumber,
      buf, len, 0
  );

  if (err <= 0) {
    return err;
  }

  /* now decode following a GET transfer */
  if (req != UVC_SET_CUR) {
    still_ctrl->bFormatIndex = buf[0];
    still_ctrl->bFrameIndex = buf[1];
    still_ctrl->bCompressionIndex = buf[2];
    still_ctrl->dwMaxVideoFrameSize = DW_TO_UINT32(buf + 3);
    still_ctrl->dwMaxPayloadTransferSize = DW_TO_UINT32(buf + 7);
  }

  return UVC_SUCCESS;
}

/** Initiate a method 2 (in stream) still capture
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in] still_ctrl Still capture control block
 */
uvc_error_t uvc_trigger_still(
    uvc_device_handle_t *devh,
    uvc_still_ctrl_t *still_ctrl) {
  uvc_stream_handle_t* stream;
  uvc_streaming_interface_t* stream_if;
  uint8_t buf;
  uvc_error_t err;

  /* Stream must be running for method 2 to work */
  stream = _uvc_get_stream_by_interface(devh, still_ctrl->bInterfaceNumber);
  if (!stream || !stream->running)
    return UVC_ERROR_NOT_SUPPORTED;

  /* Only method 2 is supported */
  stream_if = _uvc_get_stream_if(devh, still_ctrl->bInterfaceNumber);
  if(!stream_if || stream_if->bStillCaptureMethod != 2)
      return UVC_ERROR_NOT_SUPPORTED;

  /* prepare for a SET transfer */
  buf = 1;

  /* do the transfer */
  err = libusb_control_transfer(
      devh->usb_devh,
      0x21, //type set
      UVC_SET_CUR,
      (UVC_VS_STILL_IMAGE_TRIGGER_CONTROL << 8),
      still_ctrl->bInterfaceNumber,
      &buf, 1, 0);

  if (err <= 0) {
    return err;
  }

  return UVC_SUCCESS;
}

/** @brief Reconfigure stream with a new stream format.
 * @ingroup streaming
 *
 * This may be executed whether or not the stream is running.
 *
 * @param[in] strmh Stream handle
 * @param[in] ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 */
uvc_error_t uvc_stream_ctrl(uvc_stream_handle_t *strmh, uvc_stream_ctrl_t *ctrl) {
  uvc_error_t ret;

  if (strmh->stream_if->bInterfaceNumber != ctrl->bInterfaceNumber)
    return UVC_ERROR_INVALID_PARAM;

  /* @todo Allow the stream to be modified without restarting the stream */
  if (strmh->running)
    return UVC_ERROR_BUSY;

  ret = uvc_query_stream_ctrl(strmh->devh, ctrl, 0, UVC_SET_CUR);
  if (ret != UVC_SUCCESS)
    return ret;

  strmh->cur_ctrl = *ctrl;
  return UVC_SUCCESS;
}

/** @brief Gets current stream control block
 * @ingroup streaming
 *
 * This may be executed whether or not the stream is running.
 *
 * @param[in] strmh Stream handle
 * @param[out] ctrl Current control block
 */
uvc_error_t uvc_stream_get_current_ctrl(uvc_stream_handle_t *strmh, uvc_stream_ctrl_t *ctrl) {

    *ctrl = strmh->cur_ctrl;
    return UVC_SUCCESS;
}

/** @internal
 * @brief Find the descriptor for a specific frame configuration
 * @param stream_if Stream interface
 * @param format_id Index of format class descriptor
 * @param frame_id Index of frame descriptor
 */
static uvc_frame_desc_t *_uvc_find_frame_desc_stream_if(uvc_streaming_interface_t *stream_if,
    uint16_t format_id, uint16_t frame_id) {
 
  uvc_format_desc_t *format = NULL;
  uvc_frame_desc_t *frame = NULL;

  DL_FOREACH(stream_if->format_descs, format) {
    if (format->bFormatIndex == format_id) {
      DL_FOREACH(format->frame_descs, frame) {
        if (frame->bFrameIndex == frame_id)
          return frame;
      }
    }
  }

  return NULL;
}

uvc_frame_desc_t *uvc_find_frame_desc_stream(uvc_stream_handle_t *strmh,
    uint16_t format_id, uint16_t frame_id) {
  return _uvc_find_frame_desc_stream_if(strmh->stream_if, format_id, frame_id);
}

/** @internal
 * @brief Find the descriptor for a specific frame configuration
 * @param devh UVC device
 * @param format_id Index of format class descriptor
 * @param frame_id Index of frame descriptor
 */
uvc_frame_desc_t *uvc_find_frame_desc(uvc_device_handle_t *devh,
    uint16_t format_id, uint16_t frame_id) {
 
  uvc_streaming_interface_t *stream_if;
  uvc_frame_desc_t *frame;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    frame = _uvc_find_frame_desc_stream_if(stream_if, format_id, frame_id);
    if (frame)
      return frame;
  }

  return NULL;
}

/** Get a negotiated streaming control block for some common parameters.
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in,out] ctrl Control block
 * @param[in] format_class Type of streaming format
 * @param[in] width Desired frame width
 * @param[in] height Desired frame height
 * @param[in] fps Frame rate, frames per second
 */
uvc_error_t uvc_get_stream_ctrl_format_size(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    enum uvc_frame_format cf,
    int width, int height,
    int fps) {
  uvc_streaming_interface_t *stream_if;

  /* find a matching frame descriptor and interval */
  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    uvc_format_desc_t *format;

    DL_FOREACH(stream_if->format_descs, format) {
      uvc_frame_desc_t *frame;

      if (!_uvc_frame_format_matches_desc(cf, format))
        continue;

      DL_FOREACH(format->frame_descs, frame) {
        if (frame->wWidth != width || frame->wHeight != height)
          continue;

        uint32_t *interval;

        ctrl->bInterfaceNumber = stream_if->bInterfaceNumber;
        UVC_DEBUG("claiming streaming interface %d", stream_if->bInterfaceNumber );
        uvc_claim_if(devh, ctrl->bInterfaceNumber);
        /* get the max values */
        uvc_query_stream_ctrl( devh, ctrl, 1, UVC_GET_MAX);

        if (frame->intervals) {
          uint32_t target_iv = fps > 0 ? (uint32_t)(10000000U / (unsigned int)fps) : 0;
          uint32_t best_iv = 0;
          uint64_t best_diff = UINT64_MAX;
          for (interval = frame->intervals; *interval; ++interval) {
            if (fps == 0 || 10000000U / *interval == (unsigned int)fps) {
              best_iv = *interval;
              best_diff = 0;
              break;
            }
            uint64_t diff = *interval > target_iv ? (uint64_t)(*interval - target_iv)
                                                  : (uint64_t)(target_iv - *interval);
            if (diff < best_diff) {
              best_diff = diff;
              best_iv = *interval;
            }
          }
          if (best_iv != 0) {
            ctrl->bmHint = (1 << 0); /* don't negotiate interval */
            ctrl->bFormatIndex = format->bFormatIndex;
            ctrl->bFrameIndex = frame->bFrameIndex;
            ctrl->dwFrameInterval = best_iv;
            goto found;
          }
        } else {
          uint32_t interval_100ns = fps > 0 ? (uint32_t)(10000000U / (unsigned int)fps) : frame->dwDefaultFrameInterval;
          if (interval_100ns < frame->dwMinFrameInterval)
            interval_100ns = frame->dwMinFrameInterval;
          if (interval_100ns > frame->dwMaxFrameInterval)
            interval_100ns = frame->dwMaxFrameInterval;
          if (frame->dwFrameIntervalStep > 0) {
            uint32_t offset = interval_100ns - frame->dwMinFrameInterval;
            offset = (offset / frame->dwFrameIntervalStep) * frame->dwFrameIntervalStep;
            interval_100ns = frame->dwMinFrameInterval + offset;
          }
          ctrl->bmHint = (1 << 0);
          ctrl->bFormatIndex = format->bFormatIndex;
          ctrl->bFrameIndex = frame->bFrameIndex;
          ctrl->dwFrameInterval = interval_100ns;
          goto found;
        }
      }
    }
  }

  return UVC_ERROR_INVALID_MODE;

found:
  return uvc_probe_stream_ctrl(devh, ctrl);
}

/** Get a negotiated streaming control block using an exact 100 ns frame interval
 *  (preserving NTSC fractional rates such as 59.94 / 29.97 / 23.976 / 119.88 fps).
 *  Pass target_interval == 0 to use the frame's default/first interval. */
uvc_error_t uvc_get_stream_ctrl_format_size_interval(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    enum uvc_frame_format cf,
    int width, int height,
    uint32_t target_interval) {
  uvc_streaming_interface_t *stream_if;
  uint8_t best_if = 0, best_fmt = 0, best_frame = 0;
  uint32_t best_iv = 0;
  uint64_t best_diff = UINT64_MAX;
  int have_best = 0;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    uvc_format_desc_t *format;

    DL_FOREACH(stream_if->format_descs, format) {
      uvc_frame_desc_t *frame;

      if (!_uvc_frame_format_matches_desc(cf, format))
        continue;

      DL_FOREACH(format->frame_descs, frame) {
        if (frame->wWidth != width || frame->wHeight != height)
          continue;

        uint32_t cand_iv = 0;
        uint64_t cand_diff = UINT64_MAX;

        if (frame->intervals) {
          uint32_t *interval;
          if (target_interval == 0) {
            cand_iv = frame->intervals[0];
            for (interval = frame->intervals; *interval; ++interval) {
              if (*interval == frame->dwDefaultFrameInterval) {
                cand_iv = *interval;
                break;
              }
            }
            cand_diff = 0;
          } else {
            for (interval = frame->intervals; *interval; ++interval) {
              uint64_t diff = *interval > target_interval
                                  ? (uint64_t)(*interval - target_interval)
                                  : (uint64_t)(target_interval - *interval);
              if (diff < cand_diff) {
                cand_diff = diff;
                cand_iv = *interval;
                if (diff == 0)
                  break;
              }
            }
          }
        } else {
          uint32_t interval_100ns = target_interval > 0 ? target_interval : frame->dwDefaultFrameInterval;
          if (frame->dwMinFrameInterval && interval_100ns < frame->dwMinFrameInterval)
            interval_100ns = frame->dwMinFrameInterval;
          if (frame->dwMaxFrameInterval && interval_100ns > frame->dwMaxFrameInterval)
            interval_100ns = frame->dwMaxFrameInterval;
          if (frame->dwFrameIntervalStep > 0 && interval_100ns >= frame->dwMinFrameInterval) {
            uint32_t offset = interval_100ns - frame->dwMinFrameInterval;
            uint32_t step = frame->dwFrameIntervalStep;
            offset = ((offset + step / 2U) / step) * step;
            interval_100ns = frame->dwMinFrameInterval + offset;
            if (frame->dwMaxFrameInterval && interval_100ns > frame->dwMaxFrameInterval)
              interval_100ns = frame->dwMaxFrameInterval;
          }
          cand_iv = interval_100ns;
          cand_diff = target_interval > 0
                          ? (cand_iv > target_interval ? (uint64_t)(cand_iv - target_interval)
                                                       : (uint64_t)(target_interval - cand_iv))
                          : 0;
        }

        if (cand_iv != 0 && (!have_best || cand_diff < best_diff)) {
          have_best = 1;
          best_diff = cand_diff;
          best_iv = cand_iv;
          best_if = stream_if->bInterfaceNumber;
          best_fmt = format->bFormatIndex;
          best_frame = frame->bFrameIndex;
          if (best_diff == 0)
            goto found_interval;
        }
      }
    }
  }

  if (!have_best)
    return UVC_ERROR_INVALID_MODE;

found_interval:
  ctrl->bInterfaceNumber = best_if;
  UVC_DEBUG("claiming streaming interface %d", best_if);
  uvc_claim_if(devh, ctrl->bInterfaceNumber);
  /* get the max values */
  uvc_query_stream_ctrl(devh, ctrl, 1, UVC_GET_MAX);
  ctrl->bmHint = (1 << 0); /* don't negotiate interval */
  ctrl->bFormatIndex = best_fmt;
  ctrl->bFrameIndex = best_frame;
  ctrl->dwFrameInterval = best_iv;
  return uvc_probe_stream_ctrl(devh, ctrl);
}

/** Get a negotiated still control block for some common parameters.
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in] ctrl Control block
 * @param[in, out] still_ctrl Still capture control block
 * @param[in] width Desired frame width
 * @param[in] height Desired frame height
 */
uvc_error_t uvc_get_still_ctrl_format_size(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_still_ctrl_t *still_ctrl,
    int width, int height) {
  uvc_streaming_interface_t *stream_if;
  uvc_still_frame_desc_t *still;
  uvc_format_desc_t *format;
  uvc_still_frame_res_t *sizePattern;

  stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);

  /* Only method 2 is supported */
  if(!stream_if || stream_if->bStillCaptureMethod != 2)
    return UVC_ERROR_NOT_SUPPORTED;

  DL_FOREACH(stream_if->format_descs, format) {

    if (ctrl->bFormatIndex != format->bFormatIndex)
      continue;

    /* get the max values */
    uvc_query_still_ctrl(devh, still_ctrl, 1, UVC_GET_MAX);

    //look for still format
    DL_FOREACH(format->still_frame_desc, still) {
      DL_FOREACH(still->imageSizePatterns, sizePattern) {

        if (sizePattern->wWidth != width || sizePattern->wHeight != height)
          continue;

        still_ctrl->bInterfaceNumber = ctrl->bInterfaceNumber;
        still_ctrl->bFormatIndex = format->bFormatIndex;
        still_ctrl->bFrameIndex = sizePattern->bResolutionIndex;
        still_ctrl->bCompressionIndex = 0; //TODO support compression index
        goto found;
      }
    }
  }

  return UVC_ERROR_INVALID_MODE;

  found:
    return uvc_probe_still_ctrl(devh, still_ctrl);
}

static int _uvc_stream_params_negotiated(
  uvc_stream_ctrl_t *required,
  uvc_stream_ctrl_t *actual) {
    return required->bFormatIndex == actual->bFormatIndex &&
    required->bFrameIndex == actual->bFrameIndex;
}

/** @internal
 * Negotiate streaming parameters with the device
 *
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 */
uvc_error_t uvc_probe_stream_ctrl(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl) {
  uvc_stream_ctrl_t required_ctrl = *ctrl;
  uvc_error_t err;

  err = uvc_query_stream_ctrl( devh, ctrl, 1, UVC_SET_CUR );
  if (err != UVC_SUCCESS)
    return err;

  err = uvc_query_stream_ctrl( devh, ctrl, 1, UVC_GET_CUR );
  if (err != UVC_SUCCESS) {
    *ctrl = required_ctrl;
    if (ctrl->dwMaxVideoFrameSize == 0) {
      uvc_frame_desc_t *frame = uvc_find_frame_desc(devh, ctrl->bFormatIndex, ctrl->bFrameIndex);
      if (frame)
        ctrl->dwMaxVideoFrameSize = frame->dwMaxVideoFrameBufferSize;
    }
    return UVC_SUCCESS;
  }

  if(!_uvc_stream_params_negotiated(&required_ctrl, ctrl)) {
    UVC_DEBUG("Unable to negotiate streaming format");
    return UVC_ERROR_INVALID_MODE;
  }

  return UVC_SUCCESS;
}

/** @internal
 * Negotiate still parameters with the device
 *
 * @param[in] devh UVC device
 * @param[in,out] still_ctrl Still capture control block
 */
uvc_error_t uvc_probe_still_ctrl(
    uvc_device_handle_t *devh,
    uvc_still_ctrl_t *still_ctrl) {

  int res = uvc_query_still_ctrl(
    devh, still_ctrl, 1, UVC_SET_CUR
  );

  if(res == UVC_SUCCESS) {
    res = uvc_query_still_ctrl(
      devh, still_ctrl, 1, UVC_GET_CUR
    );

    if(res == UVC_SUCCESS) {
      res = uvc_query_still_ctrl(
        devh, still_ctrl, 0, UVC_SET_CUR
      );
    }
  }

  return res;
}

/** @internal
 * @brief Swap the working buffer with the presented buffer and notify consumers
 */
void _uvc_swap_buffers(uvc_stream_handle_t *strmh) {
  uint8_t *tmp_buf;

  pthread_mutex_lock(&strmh->cb_mutex);

  (void)clock_gettime(CLOCK_MONOTONIC, &strmh->capture_time_finished);

  /* swap the buffers */
  tmp_buf = strmh->holdbuf;
  strmh->hold_bytes = strmh->got_bytes;
  strmh->holdbuf = strmh->outbuf;
  strmh->outbuf = tmp_buf;
  strmh->hold_last_scr = strmh->last_scr;
  strmh->hold_pts = strmh->pts;
  strmh->hold_seq = strmh->seq;
  
  /* swap metadata buffer */
  tmp_buf = strmh->meta_holdbuf;
  strmh->meta_holdbuf = strmh->meta_outbuf;
  strmh->meta_outbuf = tmp_buf;
  strmh->meta_hold_bytes = strmh->meta_got_bytes;

  pthread_cond_broadcast(&strmh->cb_cond);
  pthread_mutex_unlock(&strmh->cb_mutex);

  strmh->seq++;
  strmh->got_bytes = 0;
  strmh->meta_got_bytes = 0;
  strmh->last_scr = 0;
  strmh->pts = 0;
}

/** @internal
 * @brief Process a payload transfer
 * 
 * Processes stream, places frames into buffer, signals listeners
 * (such as user callback thread and any polling thread) on new frame
 *
 * @param payload Contents of the payload transfer, either a packet (isochronous) or a full
 * transfer (bulk mode)
 * @param payload_len Length of the payload transfer
 */
void _uvc_process_payload(uvc_stream_handle_t *strmh, uint8_t *payload, size_t payload_len) {
  size_t header_len;
  uint8_t header_info;
  size_t data_len;

  /* magic numbers for identifying header packets from some iSight cameras */
  static uint8_t isight_tag[] = {
    0x11, 0x22, 0x33, 0x44,
    0xde, 0xad, 0xbe, 0xef, 0xde, 0xad, 0xfa, 0xce
  };

  /* ignore empty payload transfers */
  if (payload_len == 0)
    return;

  /* Certain iSight cameras have strange behavior: They send header
   * information in a packet with no image data, and then the following
   * packets have only image data, with no more headers until the next frame.
   *
   * The iSight header: len(1), flags(1 or 2), 0x11223344(4),
   * 0xdeadbeefdeadface(8), ??(16)
   */

  if (strmh->devh->is_isight &&
      (payload_len < 14 || memcmp(isight_tag, payload + 2, sizeof(isight_tag))) &&
      (payload_len < 15 || memcmp(isight_tag, payload + 3, sizeof(isight_tag)))) {
    /* The payload transfer doesn't have any iSight magic, so it's all image data */
    header_len = 0;
    data_len = payload_len;
  } else {
    header_len = payload[0];

    if (header_len > payload_len) {
      UVC_DEBUG("bogus packet: actual_len=%zd, header_len=%zd\n", payload_len, header_len);
      return;
    }

    if (strmh->devh->is_isight)
      data_len = 0;
    else
      data_len = payload_len - header_len;
  }

  if (header_len < 2) {
    header_info = 0;
  } else {
    /** @todo we should be checking the end-of-header bit */
    size_t variable_offset = 2;

    header_info = payload[1];

    if (header_info & UVC_STREAM_ERR) {
      UVC_DEBUG("bad packet: error bit set");
      return;
    }

    if (strmh->fid != (header_info & UVC_STREAM_FID) && strmh->got_bytes != 0) {
      /* The frame ID bit was flipped, but we have image data sitting
         around from prior transfers. This means the camera didn't send
         an EOF for the last transfer of the previous frame. */
      _uvc_swap_buffers(strmh);
    }

    strmh->fid = (uint8_t) (header_info & UVC_STREAM_FID);

    /* The PTS and SCR fields are announced by the flags byte but their
       presence is not implied by it: bLength has to actually cover them.
       A device that sets either bit on a two-byte header sends the reads
       below off the end of the packet. */
    if (header_info & UVC_STREAM_PTS) {
      if (header_len < variable_offset + 4) {
        UVC_DEBUG("bogus packet: PTS flag set but header_len=%zd", header_len);
        return;
      }
      strmh->pts = DW_TO_UINT32(payload + variable_offset);
      variable_offset += 4;
    }

    if (header_info & UVC_STREAM_SCR) {
      /** @todo read the SOF token counter */
      if (header_len < variable_offset + 6) {
        UVC_DEBUG("bogus packet: SCR flag set but header_len=%zd", header_len);
        return;
      }
      strmh->last_scr = DW_TO_UINT32(payload + variable_offset);
      variable_offset += 6;
    }

    if (header_len > variable_offset) {
        // Metadata is attached to header
        size_t meta_len = header_len - variable_offset;
        /* Clamp to the space left. Subtracting the other way round would
           underflow once meta_got_bytes reached the limit, since both are
           size_t. */
        if (strmh->meta_got_bytes >= LIBUVC_XFER_META_BUF_SIZE)
          meta_len = 0;
        else if (meta_len > LIBUVC_XFER_META_BUF_SIZE - strmh->meta_got_bytes)
          meta_len = LIBUVC_XFER_META_BUF_SIZE - strmh->meta_got_bytes;
        memcpy(strmh->meta_outbuf + strmh->meta_got_bytes, payload + variable_offset, meta_len);
        strmh->meta_got_bytes += meta_len;
    }
  }

  if (data_len > 0) {
    const size_t max_buf = strmh->buf_size ? strmh->buf_size : strmh->cur_ctrl.dwMaxVideoFrameSize;
    if (strmh->got_bytes >= max_buf)
      data_len = 0;
    else if (data_len > max_buf - strmh->got_bytes)
      data_len = max_buf - strmh->got_bytes;
    memcpy(strmh->outbuf + strmh->got_bytes, payload + header_len, data_len);
    strmh->got_bytes += data_len;

    if ((header_info & UVC_STREAM_EOF) || (max_buf > 0 && strmh->got_bytes == max_buf)) {
      /* The EOF bit is set, so publish the complete frame */
      _uvc_swap_buffers(strmh);
    }
  } else if ((header_info & UVC_STREAM_EOF) && strmh->got_bytes > 0) {
    _uvc_swap_buffers(strmh);
  }
}

/* Chunked UVC Bulk Payload Transfer reassembler: handles both single-URB
 * payloads (dwMaxPayloadTransferSize <= 64 KiB) and multi-URB payloads
 * (e.g. Sony A7M4 1.38 MB payload split across 64 KiB URBs + short packet/ZLP). */
void _uvc_process_bulk_transfer(uvc_stream_handle_t *strmh, uint8_t *data, size_t len) {
  const size_t max_buf = strmh->buf_size ? strmh->buf_size : strmh->cur_ctrl.dwMaxVideoFrameSize;
  const size_t max_payload = strmh->cur_ctrl.dwMaxPayloadTransferSize;

  if (len == 0) {
    const uint8_t was_eof = strmh->bulk_in_payload && !strmh->bulk_payload_skip && strmh->bulk_payload_eof;
    const int raw_complete = strmh->bulk_in_payload && !strmh->bulk_payload_skip &&
                             strmh->frame_format != UVC_FRAME_FORMAT_MJPEG &&
                             strmh->cur_ctrl.dwMaxVideoFrameSize > 0 &&
                             strmh->got_bytes >= strmh->cur_ctrl.dwMaxVideoFrameSize;
    strmh->bulk_in_payload = 0;
    strmh->bulk_payload_eof = 0;
    strmh->bulk_payload_skip = 0;
    strmh->bulk_payload_bytes = 0;
    if ((was_eof || raw_complete) && strmh->got_bytes > 0)
      _uvc_swap_buffers(strmh);
    return;
  }

  const uint8_t *payload = data;
  size_t data_len = len;

  if (!strmh->bulk_in_payload) {
    if (len < 2) {
      strmh->bad_packets++;
      return;
    }
    const uint8_t hle = data[0];
    const uint8_t bmh = data[1];
    const unsigned expected_hle = 2U + ((bmh & UVC_STREAM_PTS) ? 4U : 0U) + ((bmh & UVC_STREAM_SCR) ? 6U : 0U);
    if ((bmh & UVC_STREAM_RES) != 0 || hle < expected_hle || hle > 16U || hle > len) {
      strmh->bad_packets++;
      strmh->got_bytes = 0;
      const int short_pkt = (strmh->bulk_xfer_size > 0 && len < strmh->bulk_xfer_size);
      const int hit_max = (max_payload > 0 && len >= max_payload);
      if (!short_pkt && !hit_max) {
        strmh->bulk_in_payload = 1;
        strmh->bulk_payload_skip = 1;
        strmh->bulk_payload_eof = 0;
        strmh->bulk_payload_bytes = len;
      }
      return;
    }

    const uint8_t fid = (uint8_t)(bmh & UVC_STREAM_FID);
    const uint8_t eof = (uint8_t)((bmh & UVC_STREAM_EOF) != 0);
    const uint8_t err = (uint8_t)((bmh & UVC_STREAM_ERR) != 0);

    strmh->bulk_in_payload = 1;
    strmh->bulk_payload_bytes = len;
    strmh->bulk_payload_eof = eof;
    strmh->bulk_payload_skip = 0;

    if (err) {
      strmh->err_packets++;
      strmh->got_bytes = 0;
      strmh->bulk_payload_skip = 1;
      strmh->have_fid = 1;
      strmh->fid = fid;
    } else {
      if (strmh->have_fid && strmh->fid != fid && strmh->got_bytes > 0) {
        _uvc_swap_buffers(strmh);
      }
      strmh->have_fid = 1;
      strmh->fid = fid;
      size_t var_off = 2;
      if ((bmh & UVC_STREAM_PTS) && hle >= 6) {
        strmh->pts = DW_TO_UINT32(data + var_off);
        var_off += 4;
      }
      if ((bmh & UVC_STREAM_SCR) && hle >= var_off + 6) {
        strmh->last_scr = DW_TO_UINT32(data + var_off);
        var_off += 6;
      }
      payload = data + hle;
      data_len = len - hle;
    }
  } else {
    strmh->bulk_payload_bytes += len;
  }

  if (!strmh->bulk_payload_skip && data_len > 0) {
    if (strmh->frame_format == UVC_FRAME_FORMAT_MJPEG && strmh->got_bytes == 0 && data_len >= 2 &&
        (payload[0] != 0xFF || payload[1] != 0xD8)) {
      strmh->bad_packets++;
      strmh->bulk_payload_skip = 1;
    } else if (strmh->got_bytes < max_buf) {
      size_t copy_len = data_len;
      if (strmh->got_bytes + copy_len > max_buf)
        copy_len = max_buf - strmh->got_bytes;
      memcpy(strmh->outbuf + strmh->got_bytes, payload, copy_len);
      strmh->got_bytes += copy_len;
    }
  }

  const int short_pkt = (strmh->bulk_xfer_size > 0 && len < strmh->bulk_xfer_size);
  const int hit_max = (max_payload > 0 && strmh->bulk_payload_bytes >= max_payload);
  if (short_pkt || hit_max) {
    const uint8_t was_eof = !strmh->bulk_payload_skip && strmh->bulk_payload_eof;
    const int raw_complete = !strmh->bulk_payload_skip &&
                             strmh->frame_format != UVC_FRAME_FORMAT_MJPEG &&
                             strmh->cur_ctrl.dwMaxVideoFrameSize > 0 &&
                             strmh->got_bytes >= strmh->cur_ctrl.dwMaxVideoFrameSize;
    strmh->bulk_in_payload = 0;
    strmh->bulk_payload_eof = 0;
    strmh->bulk_payload_skip = 0;
    strmh->bulk_payload_bytes = 0;
    if ((was_eof || raw_complete) && strmh->got_bytes > 0)
      _uvc_swap_buffers(strmh);
  }
}

static void _uvc_retire_transfer_locked(uvc_stream_handle_t *strmh, struct libusb_transfer *transfer, int fatal_code) {
  int i;
  for (i = 0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
    if (strmh->transfers[i] == transfer) {
      free(transfer->buffer);
      libusb_free_transfer(transfer);
      strmh->transfers[i] = NULL;
      if (strmh->active_transfers > 0)
        strmh->active_transfers--;
      break;
    }
  }
  if (fatal_code != 0 && strmh->fatal_error == 0) {
    strmh->fatal_error = fatal_code;
  } else if (strmh->running && strmh->active_transfers == 0 && strmh->fatal_error == 0) {
    strmh->fatal_error = UVC_ERROR_IO;
  }
  pthread_cond_broadcast(&strmh->cb_cond);
}

/** @internal
 * @brief Stream transfer callback
 *
 * Processes stream, places frames into buffer, signals listeners
 * (such as user callback thread and any polling thread) on new frame
 *
 * @param transfer Active transfer
 */
void LIBUSB_CALL _uvc_stream_callback(struct libusb_transfer *transfer) {
  uvc_stream_handle_t *strmh = transfer->user_data;

  int resubmit = 1;
  int fatal_code = 0;

  switch (transfer->status) {
  case LIBUSB_TRANSFER_COMPLETED:
    if (transfer->type != LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
      /* Bulk mode transfer: reassemble single- or multi-URB Bulk payloads. */
      _uvc_process_bulk_transfer(strmh, transfer->buffer, (size_t)transfer->actual_length);
    } else {
      /* This is an isochronous mode transfer, so each packet has a payload transfer */
      int packet_id;

      for (packet_id = 0; packet_id < transfer->num_iso_packets; ++packet_id) {
        uint8_t *pktbuf;
        struct libusb_iso_packet_descriptor *pkt;

        pkt = transfer->iso_packet_desc + packet_id;

        if (pkt->status != 0) {
          UVC_DEBUG("bad packet (isochronous transfer); pkt_id=%d status: %s(%d), actual_length=%d", packet_id, libusb_error_name(pkt->status), pkt->status, pkt->actual_length);
          continue;
        }

        pktbuf = libusb_get_iso_packet_buffer_simple(transfer, packet_id);

        _uvc_process_payload(strmh, pktbuf, pkt->actual_length);
      }
    }
    break;
  case LIBUSB_TRANSFER_NO_DEVICE:
    fatal_code = UVC_ERROR_NO_DEVICE;
    resubmit = 0;
    break;
  case LIBUSB_TRANSFER_CANCELLED:
  case LIBUSB_TRANSFER_ERROR:
    resubmit = 0;
    break;
  case LIBUSB_TRANSFER_TIMED_OUT:
  case LIBUSB_TRANSFER_STALL:
  case LIBUSB_TRANSFER_OVERFLOW:
    UVC_DEBUG("retrying transfer, status = %d", transfer->status);
    break;
  }

  /* Serialize running check, resubmit, and transfer retirement with
   * uvc_stream_start() and uvc_stream_stop_timeout() under cb_mutex. */
  pthread_mutex_lock(&strmh->cb_mutex);
  if (resubmit && strmh->running && strmh->fatal_error == 0) {
    int libusbRet = libusb_submit_transfer(transfer);
    if (libusbRet < 0) {
      const int err_code = (libusbRet == LIBUSB_ERROR_NO_DEVICE) ? UVC_ERROR_NO_DEVICE : 0;
      _uvc_retire_transfer_locked(strmh, transfer, err_code);
    }
  } else {
    _uvc_retire_transfer_locked(strmh, transfer, fatal_code);
  }
  pthread_mutex_unlock(&strmh->cb_mutex);
}

/** Begin streaming video from the camera into the callback function.
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 * @param flags Stream setup flags, currently undefined. Set this to zero. The lower bit
 * is reserved for backward compatibility.
 */
uvc_error_t uvc_start_streaming(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_frame_callback_t *cb,
    void *user_ptr,
    uint8_t flags
) {
  uvc_error_t ret;
  uvc_stream_handle_t *strmh;

  ret = uvc_stream_open_ctrl(devh, &strmh, ctrl);
  if (ret != UVC_SUCCESS)
    return ret;

  ret = uvc_stream_start(strmh, cb, user_ptr, flags);
  if (ret != UVC_SUCCESS) {
    uvc_stream_close(strmh);
    return ret;
  }

  return UVC_SUCCESS;
}

/** Begin streaming video from the camera into the callback function.
 * @ingroup streaming
 *
 * @deprecated The stream type (bulk vs. isochronous) will be determined by the
 * type of interface associated with the uvc_stream_ctrl_t parameter, regardless
 * of whether the caller requests isochronous streaming. Please switch to
 * uvc_start_streaming().
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 */
uvc_error_t uvc_start_iso_streaming(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_frame_callback_t *cb,
    void *user_ptr
) {
  return uvc_start_streaming(devh, ctrl, cb, user_ptr, 0);
}

static uvc_stream_handle_t *_uvc_get_stream_by_interface(uvc_device_handle_t *devh, int interface_idx) {
  uvc_stream_handle_t *strmh;

  DL_FOREACH(devh->streams, strmh) {
    if (strmh->stream_if->bInterfaceNumber == interface_idx)
      return strmh;
  }

  return NULL;
}

static uvc_streaming_interface_t *_uvc_get_stream_if(uvc_device_handle_t *devh, int interface_idx) {
  uvc_streaming_interface_t *stream_if;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    if (stream_if->bInterfaceNumber == interface_idx)
      return stream_if;
  }
  
  return NULL;
}

/** Open a new video stream.
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 */
uvc_error_t uvc_stream_open_ctrl(uvc_device_handle_t *devh, uvc_stream_handle_t **strmhp, uvc_stream_ctrl_t *ctrl) {
  /* Chosen frame and format descriptors */
  uvc_stream_handle_t *strmh = NULL;
  uvc_streaming_interface_t *stream_if;
  uvc_error_t ret;

  UVC_ENTER();

  if (_uvc_get_stream_by_interface(devh, ctrl->bInterfaceNumber) != NULL) {
    ret = UVC_ERROR_BUSY; /* Stream is already opened */
    goto fail;
  }

  stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);
  if (!stream_if) {
    ret = UVC_ERROR_INVALID_PARAM;
    goto fail;
  }

  strmh = calloc(1, sizeof(*strmh));
  if (!strmh) {
    ret = UVC_ERROR_NO_MEM;
    goto fail;
  }
  strmh->devh = devh;
  strmh->stream_if = stream_if;
  strmh->frame.library_owns_data = 1;

  ret = uvc_claim_if(strmh->devh, strmh->stream_if->bInterfaceNumber);
  if (ret != UVC_SUCCESS)
    goto fail;

  ret = uvc_stream_ctrl(strmh, ctrl);
  if (ret != UVC_SUCCESS)
    goto fail;

  // Set up the streaming status and data space
  strmh->running = 0;

  {
    size_t buf_sz = ctrl->dwMaxVideoFrameSize;
    uvc_frame_desc_t *fdesc = uvc_find_frame_desc_stream(strmh, ctrl->bFormatIndex, ctrl->bFrameIndex);
    if (fdesc && fdesc->dwMaxVideoFrameBufferSize > buf_sz)
      buf_sz = fdesc->dwMaxVideoFrameBufferSize;
    if (fdesc && buf_sz < (size_t)fdesc->wWidth * (size_t)fdesc->wHeight * 2U)
      buf_sz = (size_t)fdesc->wWidth * (size_t)fdesc->wHeight * 2U;
    if (buf_sz < 256U * 1024U)
      buf_sz = 256U * 1024U;
    if (buf_sz > LIBUVC_MAX_FRAME_BYTES)
      buf_sz = LIBUVC_MAX_FRAME_BYTES;
    strmh->buf_size = buf_sz;
  }

  strmh->outbuf = malloc( strmh->buf_size );
  strmh->holdbuf = malloc( strmh->buf_size );

  strmh->meta_outbuf = malloc( LIBUVC_XFER_META_BUF_SIZE );
  strmh->meta_holdbuf = malloc( LIBUVC_XFER_META_BUF_SIZE );
  if (!strmh->outbuf || !strmh->holdbuf || !strmh->meta_outbuf || !strmh->meta_holdbuf) {
    free(strmh->outbuf);
    free(strmh->holdbuf);
    free(strmh->meta_outbuf);
    free(strmh->meta_holdbuf);
    uvc_release_if(strmh->devh, strmh->stream_if->bInterfaceNumber);
    ret = UVC_ERROR_NO_MEM;
    goto fail;
  }
   
  pthread_mutex_init(&strmh->cb_mutex, NULL);
  {
    pthread_condattr_t cattr;
    int have_attr = (pthread_condattr_init(&cattr) == 0);
    if (have_attr && pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0)
      strmh->monotonic_cond = 1;
    pthread_cond_init(&strmh->cb_cond, have_attr ? &cattr : NULL);
    if (have_attr)
      pthread_condattr_destroy(&cattr);
  }

  DL_APPEND(devh->streams, strmh);

  *strmhp = strmh;

  UVC_EXIT(0);
  return UVC_SUCCESS;

fail:
  if(strmh)
    free(strmh);
  UVC_EXIT(ret);
  return ret;
}

/** Begin streaming video from the stream into the callback function.
 * @ingroup streaming
 *
 * @param strmh UVC stream
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 * @param flags Stream setup flags, currently undefined. Set this to zero. The lower bit
 * is reserved for backward compatibility.
 */
uvc_error_t uvc_stream_start(
    uvc_stream_handle_t *strmh,
    uvc_frame_callback_t *cb,
    void *user_ptr,
    uint8_t flags
) {
  /* USB interface we'll be using */
  const struct libusb_interface *interface;
  int interface_id;
  char isochronous;
  uvc_frame_desc_t *frame_desc;
  uvc_format_desc_t *format_desc;
  uvc_stream_ctrl_t *ctrl;
  uvc_error_t ret;
  /* Total amount of data per transfer */
  size_t total_transfer_size = 0;
  struct libusb_transfer *transfer;
  int transfer_id;

  ctrl = &strmh->cur_ctrl;

  UVC_ENTER();

  if (strmh->running) {
    UVC_EXIT(UVC_ERROR_BUSY);
    return UVC_ERROR_BUSY;
  }

  strmh->running = 1;
  strmh->seq = 1;
  strmh->fid = 0;
  strmh->pts = 0;
  strmh->last_scr = 0;

  frame_desc = uvc_find_frame_desc_stream(strmh, ctrl->bFormatIndex, ctrl->bFrameIndex);
  if (!frame_desc) {
    ret = UVC_ERROR_INVALID_PARAM;
    goto fail;
  }
  format_desc = frame_desc->parent;

  strmh->frame_format = uvc_frame_format_for_desc(format_desc);
  if (strmh->frame_format == UVC_FRAME_FORMAT_UNKNOWN) {
    ret = UVC_ERROR_NOT_SUPPORTED;
    goto fail;
  }

  // Get the interface that provides the chosen format and frame configuration
  interface_id = strmh->stream_if->bInterfaceNumber;
  interface = &strmh->devh->info->config->interface[interface_id];

  /* Determine ISO vs Bulk from the actual endpoint descriptor rather than
   * num_altsetting > 1: cameras such as Sony A7M4 expose alt0/alt1 on a
   * Bulk VS interface and would otherwise be misclassified as ISO. */
  isochronous = 0;
  int bulk_alt_setting = -1;
  {
    int alt_i, ep_i;
    for (alt_i = 0; alt_i < interface->num_altsetting; alt_i++) {
      const struct libusb_interface_descriptor *alt = interface->altsetting + alt_i;
      for (ep_i = 0; ep_i < alt->bNumEndpoints; ep_i++) {
        const struct libusb_endpoint_descriptor *ep = alt->endpoint + ep_i;
        if (ep->bEndpointAddress != format_desc->parent->bEndpointAddress)
          continue;
        if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
          isochronous = 1;
        } else if ((ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK &&
                   bulk_alt_setting < 0) {
          bulk_alt_setting = alt->bAlternateSetting;
        }
      }
    }
  }
  strmh->is_bulk = !isochronous;
  strmh->bulk_in_payload = 0;
  strmh->bulk_payload_eof = 0;
  strmh->bulk_payload_skip = 0;
  strmh->bulk_payload_bytes = 0;
  strmh->have_fid = 0;
  strmh->stop_timed_out = 0;
  strmh->err_packets = 0;
  strmh->bad_packets = 0;

  if (isochronous) {
    UVC_DEBUG("isochronous transfer mode:  num_altsetting=%d", interface->num_altsetting);
    /* For isochronous streaming, we choose an appropriate altsetting for the endpoint
     * and set up several transfers */
    const struct libusb_interface_descriptor *altsetting = 0;
    const struct libusb_endpoint_descriptor *endpoint = 0;
    /* The greatest number of bytes that the device might provide, per packet, in this
     * configuration */
    size_t config_bytes_per_packet;
    /* Number of packets per transfer */
    size_t packets_per_transfer = 0;
    /* Size of packet transferable from the chosen endpoint */
    size_t endpoint_bytes_per_packet = 0;
    /* Index of the altsetting */
    int alt_idx, ep_idx;
    
    config_bytes_per_packet = strmh->cur_ctrl.dwMaxPayloadTransferSize;

    /* Go through the altsettings and find one whose packets are at least
     * as big as our format's maximum per-packet usage. Assume that the
     * packet sizes are increasing. */
    for (alt_idx = 0; alt_idx < interface->num_altsetting; alt_idx++) {
      altsetting = interface->altsetting + alt_idx;
      endpoint_bytes_per_packet = 0;

      /* Find the endpoint with the number specified in the VS header */
      for (ep_idx = 0; ep_idx < altsetting->bNumEndpoints; ep_idx++) {
        endpoint = altsetting->endpoint + ep_idx;
        if (endpoint->bEndpointAddress != format_desc->parent->bEndpointAddress)
          continue;

        struct libusb_ss_endpoint_companion_descriptor *ep_comp = 0;
        libusb_get_ss_endpoint_companion_descriptor(NULL, endpoint, &ep_comp);
        if (ep_comp)
        {
          endpoint_bytes_per_packet = ep_comp->wBytesPerInterval;
          libusb_free_ss_endpoint_companion_descriptor(ep_comp);
          break;
        }
        else
        {
          endpoint_bytes_per_packet = endpoint->wMaxPacketSize;
          // wMaxPacketSize: [unused:2 (multiplier-1):3 size:11]
          endpoint_bytes_per_packet = (endpoint_bytes_per_packet & 0x07ff) *
            (((endpoint_bytes_per_packet >> 11) & 3) + 1);
          break;
        }
      }

      if (endpoint_bytes_per_packet >= config_bytes_per_packet) {
        /* Transfers will be at most one frame long: Divide the maximum frame size
         * by the size of the endpoint and round up */
        packets_per_transfer = (ctrl->dwMaxVideoFrameSize +
                                endpoint_bytes_per_packet - 1) / endpoint_bytes_per_packet;

        /* But keep a reasonable limit: Otherwise we start dropping data */
        if (packets_per_transfer > LIBUVC_PACKETS_PER_TRANSFER_MAX)
          packets_per_transfer = LIBUVC_PACKETS_PER_TRANSFER_MAX;
        
        total_transfer_size = packets_per_transfer * endpoint_bytes_per_packet;
        break;
      }
    }

    /* If we searched through all the altsettings and found nothing usable */
    if (alt_idx == interface->num_altsetting) {
      ret = UVC_ERROR_INVALID_MODE;
      goto fail;
    }

    /* Select the altsetting */
    ret = libusb_set_interface_alt_setting(strmh->devh->usb_devh,
                                           altsetting->bInterfaceNumber,
                                           altsetting->bAlternateSetting);
    if (ret != UVC_SUCCESS) {
      UVC_DEBUG("libusb_set_interface_alt_setting failed");
      goto fail;
    }

  /* Set up the transfers */
  for (transfer_id = 0; transfer_id < LIBUVC_NUM_TRANSFER_BUFS; ++transfer_id) {
      transfer = libusb_alloc_transfer(packets_per_transfer);
      strmh->transfers[transfer_id] = transfer;      
      strmh->transfer_bufs[transfer_id] = malloc(total_transfer_size);

      libusb_fill_iso_transfer(
        transfer, strmh->devh->usb_devh, format_desc->parent->bEndpointAddress,
        strmh->transfer_bufs[transfer_id],
        total_transfer_size, packets_per_transfer, _uvc_stream_callback, (void*) strmh, 5000);

      libusb_set_iso_packet_lengths(transfer, endpoint_bytes_per_packet);
    }
  } else {
    if (bulk_alt_setting >= 0 && interface->num_altsetting > 1) {
      libusb_set_interface_alt_setting(strmh->devh->usb_devh, interface_id, bulk_alt_setting);
    }
    size_t bulk_xfer_size = strmh->cur_ctrl.dwMaxPayloadTransferSize;
    if (bulk_xfer_size == 0 || bulk_xfer_size > LIBUVC_BULK_MAX_XFER_SIZE)
      bulk_xfer_size = LIBUVC_BULK_MAX_XFER_SIZE;
    strmh->bulk_xfer_size = bulk_xfer_size;

    for (transfer_id = 0; transfer_id < LIBUVC_NUM_TRANSFER_BUFS;
        ++transfer_id) {
      transfer = libusb_alloc_transfer(0);
      strmh->transfers[transfer_id] = transfer;
      strmh->transfer_bufs[transfer_id] = malloc ( bulk_xfer_size );
      if (!transfer || !strmh->transfer_bufs[transfer_id]) {
        free(strmh->transfer_bufs[transfer_id]);
        strmh->transfer_bufs[transfer_id] = NULL;
        if (transfer)
          libusb_free_transfer(transfer);
        strmh->transfers[transfer_id] = NULL;
        for (int k = 0; k < transfer_id; k++) {
          free(strmh->transfer_bufs[k]);
          strmh->transfer_bufs[k] = NULL;
          libusb_free_transfer(strmh->transfers[k]);
          strmh->transfers[k] = NULL;
        }
        ret = UVC_ERROR_NO_MEM;
        goto fail;
      }
      libusb_fill_bulk_transfer ( transfer, strmh->devh->usb_devh,
          format_desc->parent->bEndpointAddress,
          strmh->transfer_bufs[transfer_id],
          (int)bulk_xfer_size, _uvc_stream_callback,
          ( void* ) strmh, 5000 );
    }
  }

  strmh->user_cb = cb;
  strmh->user_ptr = user_ptr;

  /* If the user wants it, set up a thread that calls the user's function
   * with the contents of each frame.
   */
  if (cb) {
    pthread_create(&strmh->cb_thread, NULL, _uvc_user_caller, (void*) strmh);
  }

  /* Serialize initial transfer submission and partial-failure cleanup with
   * _uvc_stream_callback() so callbacks never scan or mutate transfers[]
   * concurrently with startup cleanup. */
  pthread_mutex_lock(&strmh->cb_mutex);
  strmh->active_transfers = 0;
  strmh->fatal_error = 0;
  ret = UVC_SUCCESS;
  for (transfer_id = 0; transfer_id < LIBUVC_NUM_TRANSFER_BUFS;
      transfer_id++) {
    ret = libusb_submit_transfer(strmh->transfers[transfer_id]);
    if (ret != UVC_SUCCESS) {
      UVC_DEBUG("libusb_submit_transfer failed: %d",ret);
      break;
    }
    strmh->active_transfers++;
  }

  int num_submitted = transfer_id;
  if ( ret != UVC_SUCCESS && transfer_id >= 0 ) {
    for ( ; transfer_id < LIBUVC_NUM_TRANSFER_BUFS; transfer_id++) {
      free ( strmh->transfers[transfer_id]->buffer );
      libusb_free_transfer ( strmh->transfers[transfer_id]);
      strmh->transfers[transfer_id] = 0;
    }
  }
  pthread_mutex_unlock(&strmh->cb_mutex);

  if ( ret != UVC_SUCCESS ) {
    if (num_submitted == 0) {
      uvc_stream_stop(strmh);
      UVC_EXIT(ret);
      return ret;
    }
    ret = UVC_SUCCESS;
  }

  UVC_EXIT(ret);
  return ret;
fail:
  strmh->running = 0;
  UVC_EXIT(ret);
  return ret;
}

/** Begin streaming video from the stream into the callback function.
 * @ingroup streaming
 *
 * @deprecated The stream type (bulk vs. isochronous) will be determined by the
 * type of interface associated with the uvc_stream_ctrl_t parameter, regardless
 * of whether the caller requests isochronous streaming. Please switch to
 * uvc_stream_start().
 *
 * @param strmh UVC stream
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 */
uvc_error_t uvc_stream_start_iso(
    uvc_stream_handle_t *strmh,
    uvc_frame_callback_t *cb,
    void *user_ptr
) {
  return uvc_stream_start(strmh, cb, user_ptr, 0);
}

/** @internal
 * @brief User callback runner thread
 * @note There should be at most one of these per currently streaming device
 * @param arg Device handle
 */
void *_uvc_user_caller(void *arg) {
  uvc_stream_handle_t *strmh = (uvc_stream_handle_t *) arg;

  uint32_t last_seq = 0;

  do {
    pthread_mutex_lock(&strmh->cb_mutex);

    while (strmh->running && last_seq == strmh->hold_seq) {
      pthread_cond_wait(&strmh->cb_cond, &strmh->cb_mutex);
    }

    if (!strmh->running) {
      pthread_mutex_unlock(&strmh->cb_mutex);
      break;
    }
    
    last_seq = strmh->hold_seq;
    _uvc_populate_frame(strmh);
    
    pthread_mutex_unlock(&strmh->cb_mutex);
    
    strmh->user_cb(&strmh->frame, strmh->user_ptr);
  } while(1);

  return NULL; // return value ignored
}

/** @internal
 * @brief Populate the fields of a frame to be handed to user code
 * must be called with stream cb lock held!
 */
void _uvc_populate_frame(uvc_stream_handle_t *strmh) {
  uvc_frame_t *frame = &strmh->frame;
  uvc_frame_desc_t *frame_desc;

  /** @todo this stuff that hits the main config cache should really happen
   * in start() so that only one thread hits these data. all of this stuff
   * is going to be reopen_on_change anyway
   */

  frame_desc = uvc_find_frame_desc_stream(strmh, strmh->cur_ctrl.bFormatIndex,
				   strmh->cur_ctrl.bFrameIndex);

  frame->frame_format = strmh->frame_format;
  
  frame->width = frame_desc->wWidth;
  frame->height = frame_desc->wHeight;
  
  switch (frame->frame_format) {
  case UVC_FRAME_FORMAT_BGR:
    frame->step = frame->width * 3;
    break;
  case UVC_FRAME_FORMAT_YUYV:
    frame->step = frame->width * 2;
    break;
  case UVC_FRAME_FORMAT_NV12:
  case UVC_FRAME_FORMAT_NV21:
  case UVC_FRAME_FORMAT_I420:
    frame->step = frame->width;
    break;
  case UVC_FRAME_FORMAT_P010:
    frame->step = frame->width * 2;
        break;
  case UVC_FRAME_FORMAT_MJPEG:
    frame->step = 0;
    break;
  case UVC_FRAME_FORMAT_H264:
    frame->step = 0;
    break;
  default:
    frame->step = 0;
    break;
  }

  frame->sequence = strmh->hold_seq;
  frame->capture_time_finished = strmh->capture_time_finished;

  /* copy the image data from the hold buffer to the frame (unnecessary extra buf?) */
  if (frame->data_bytes < strmh->hold_bytes) {
    frame->data = realloc(frame->data, strmh->hold_bytes);
  }
  frame->data_bytes = strmh->hold_bytes;
  memcpy(frame->data, strmh->holdbuf, frame->data_bytes);

  if (strmh->meta_hold_bytes > 0)
  {
      if (frame->metadata_bytes < strmh->meta_hold_bytes)
      {
          frame->metadata = realloc(frame->metadata, strmh->meta_hold_bytes);
      }
      frame->metadata_bytes = strmh->meta_hold_bytes;
      memcpy(frame->metadata, strmh->meta_holdbuf, frame->metadata_bytes);
  }
}

/** Poll for a frame
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param[out] frame Location to store pointer to captured frame (NULL on error)
 * @param timeout_us >0: Wait at most N microseconds; 0: Wait indefinitely; -1: return immediately
 */
uvc_error_t uvc_stream_get_frame(uvc_stream_handle_t *strmh,
			  uvc_frame_t **frame,
			  int32_t timeout_us) {
  time_t add_secs;
  time_t add_nsecs;
  struct timespec ts;

  if (!strmh->running)
    return UVC_ERROR_INVALID_PARAM;

  if (strmh->user_cb)
    return UVC_ERROR_CALLBACK_EXISTS;

  pthread_mutex_lock(&strmh->cb_mutex);

  if (strmh->last_polled_seq < strmh->hold_seq) {
    _uvc_populate_frame(strmh);
    *frame = &strmh->frame;
    strmh->last_polled_seq = strmh->hold_seq;
  } else if (strmh->fatal_error != 0) {
    const uvc_error_t ferr = (uvc_error_t)strmh->fatal_error;
    *frame = NULL;
    pthread_mutex_unlock(&strmh->cb_mutex);
    return ferr;
  } else if (timeout_us != -1) {
    if (timeout_us == 0) {
      pthread_cond_wait(&strmh->cb_cond, &strmh->cb_mutex);
    } else {
      add_secs = timeout_us / 1000000;
      add_nsecs = (timeout_us % 1000000) * 1000;
      ts.tv_sec = 0;
      ts.tv_nsec = 0;

#if _POSIX_TIMERS > 0
      clock_gettime(strmh->monotonic_cond ? CLOCK_MONOTONIC : CLOCK_REALTIME, &ts);
#else
      struct timeval tv;
      gettimeofday(&tv, NULL);
      ts.tv_sec = tv.tv_sec;
      ts.tv_nsec = tv.tv_usec * 1000;
#endif

      ts.tv_sec += add_secs;
      ts.tv_nsec += add_nsecs;

      /* pthread_cond_timedwait FAILS with EINVAL if ts.tv_nsec > 1000000000 (1 billion)
       * Since we are just adding values to the timespec, we have to increment the seconds if nanoseconds is greater than 1 billion,
       * and then re-adjust the nanoseconds in the correct range.
       * */
      ts.tv_sec += ts.tv_nsec / 1000000000;
      ts.tv_nsec = ts.tv_nsec % 1000000000;

      int err = pthread_cond_timedwait(&strmh->cb_cond, &strmh->cb_mutex, &ts);

      //TODO: How should we handle EINVAL?
      if (err) {
        *frame = NULL;
        pthread_mutex_unlock(&strmh->cb_mutex);
        return err == ETIMEDOUT ? UVC_ERROR_TIMEOUT : UVC_ERROR_OTHER;
      }
    }
    
    if (strmh->last_polled_seq < strmh->hold_seq) {
      _uvc_populate_frame(strmh);
      *frame = &strmh->frame;
      strmh->last_polled_seq = strmh->hold_seq;
    } else if (strmh->fatal_error != 0) {
      const uvc_error_t ferr = (uvc_error_t)strmh->fatal_error;
      *frame = NULL;
      pthread_mutex_unlock(&strmh->cb_mutex);
      return ferr;
    } else {
      *frame = NULL;
    }
  } else {
    *frame = NULL;
  }

  pthread_mutex_unlock(&strmh->cb_mutex);

  return UVC_SUCCESS;
}

/** @brief Stop streaming video
 * @ingroup streaming
 *
 * Closes all streams, ends threads and cancels pollers
 *
 * @param devh UVC device
 */
void uvc_stop_streaming(uvc_device_handle_t *devh) {
  uvc_stream_handle_t *strmh, *strmh_tmp;

  DL_FOREACH_SAFE(devh->streams, strmh, strmh_tmp) {
    uvc_stream_close(strmh);
  }
}

/** @brief Stop stream.
 * @ingroup streaming
 *
 * Stops stream, ends threads and cancels pollers
 *
 * @param devh UVC device
 */
uvc_error_t uvc_stream_stop_timeout(uvc_stream_handle_t *strmh, unsigned timeout_ms) {
  int i;
  uvc_error_t ret = UVC_SUCCESS;

  pthread_mutex_lock(&strmh->cb_mutex);
  if (!strmh->running) {
    pthread_mutex_unlock(&strmh->cb_mutex);
    return UVC_ERROR_INVALID_PARAM;
  }

  strmh->running = 0;
  strmh->stop_timed_out = 0;

  /* Cancel while holding cb_mutex so _uvc_stream_callback() cannot free a
   * transfer pointer before libusb_cancel_transfer() returns. */
  for (i = 0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
    if (strmh->transfers[i] != NULL)
      libusb_cancel_transfer(strmh->transfers[i]);
  }
  struct timespec deadline;
  int have_deadline = 0;
  if (timeout_ms > 0) {
    if (clock_gettime(strmh->monotonic_cond ? CLOCK_MONOTONIC : CLOCK_REALTIME, &deadline) == 0) {
      deadline.tv_sec += timeout_ms / 1000U;
      deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
      if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
      }
      have_deadline = 1;
    }
  }

  do {
    for(i=0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
      if(strmh->transfers[i] != NULL)
        break;
    }
    if(i == LIBUVC_NUM_TRANSFER_BUFS )
      break;
    if (have_deadline) {
      int werr = pthread_cond_timedwait(&strmh->cb_cond, &strmh->cb_mutex, &deadline);
      if (werr == ETIMEDOUT) {
        strmh->stop_timed_out = 1;
        ret = UVC_ERROR_TIMEOUT;
        break;
      }
    } else {
      pthread_cond_wait(&strmh->cb_cond, &strmh->cb_mutex);
    }
  } while(1);
  // Kick the user thread awake
  pthread_cond_broadcast(&strmh->cb_cond);
  pthread_mutex_unlock(&strmh->cb_mutex);

  if (strmh->user_cb) {
    pthread_join(strmh->cb_thread, NULL);
  }

  return ret;
}

uvc_error_t uvc_stream_stop(uvc_stream_handle_t *strmh) {
  return uvc_stream_stop_timeout(strmh, LIBUVC_STOP_TIMEOUT_MS);
}

int uvc_stream_stop_timed_out(const uvc_stream_handle_t *strmh) {
  return strmh ? (int)strmh->stop_timed_out : 0;
}

int uvc_stream_try_drain(uvc_stream_handle_t *strmh, unsigned timeout_ms) {
  if (!strmh)
    return 1;
  pthread_mutex_lock(&strmh->cb_mutex);
  struct timespec deadline;
  int have_deadline = 0;
  if (timeout_ms > 0 &&
      clock_gettime(strmh->monotonic_cond ? CLOCK_MONOTONIC : CLOCK_REALTIME, &deadline) == 0) {
    deadline.tv_sec += timeout_ms / 1000U;
    deadline.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
      deadline.tv_sec += 1;
      deadline.tv_nsec -= 1000000000L;
    }
    have_deadline = 1;
  }
  int drained = 0;
  for (;;) {
    int i;
    for (i = 0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
      if (strmh->transfers[i] != NULL)
        break;
    }
    if (i == LIBUVC_NUM_TRANSFER_BUFS) {
      strmh->stop_timed_out = 0;
      drained = 1;
      break;
    }
    if (!have_deadline)
      break;
    if (pthread_cond_timedwait(&strmh->cb_cond, &strmh->cb_mutex, &deadline) == ETIMEDOUT)
      break;
  }
  pthread_mutex_unlock(&strmh->cb_mutex);
  return drained;
}

void uvc_stream_get_stats(const uvc_stream_handle_t *strmh, uint64_t *err_packets, uint64_t *bad_packets) {
  if (err_packets)
    *err_packets = strmh ? strmh->err_packets : 0;
  if (bad_packets)
    *bad_packets = strmh ? strmh->bad_packets : 0;
}

/** @brief Close stream.
 * @ingroup streaming
 *
 * Closes stream, frees handle and all streaming resources.
 *
 * @param strmh UVC stream handle
 */
void uvc_stream_close(uvc_stream_handle_t *strmh) {
  if (strmh->running)
    uvc_stream_stop(strmh);

  uvc_release_if(strmh->devh, strmh->stream_if->bInterfaceNumber);

  DL_DELETE(strmh->devh->streams, strmh);

  if (strmh->stop_timed_out)
    return;

  if (strmh->frame.data)
    free(strmh->frame.data);

  if (strmh->frame.metadata)
    free(strmh->frame.metadata);

  free(strmh->outbuf);
  free(strmh->holdbuf);

  free(strmh->meta_outbuf);
  free(strmh->meta_holdbuf);

  pthread_cond_destroy(&strmh->cb_cond);
  pthread_mutex_destroy(&strmh->cb_mutex);

  free(strmh);
}
