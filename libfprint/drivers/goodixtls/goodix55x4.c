// Goodix Tls driver for libfprint

// Copyright (C) 2021 Alexander Meiler <alex.meiler@protonmail.com>
// Copyright (C) 2021 Matthieu CHARETTE <matthieu.charette@gmail.com>
// Copyright (C) 2021 Alireza S.N. <alireza6677@gmail.com>

// This library is free software; you can redistribute it and/or
// modify it under the terms of the GNU Lesser General Public
// License as published by the Free Software Foundation; either
// version 2.1 of the License, or (at your option) any later version.

// This library is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// Lesser General Public License for more details.

// You should have received a copy of the GNU Lesser General Public
// License along with this library; if not, write to the Free Software
// Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

// Changed 2026-12-14: existing-key 27c6:55a4 path. One lamp command turns the
// indicator on at the first finger wait of an open, and one turns it off when
// that open closes. Retry a busy channel and record lamp-on only after USB OUT
// succeeds, even if the acknowledgement is lost. Debug frame dumps are removed.
// A failed USB claim or release is reported to libfprint.
// Changed 2026-12-18: when the first detection command times out after an
// acknowledgement that the MCU has no config, read OTP, upload that
// calibration once, and retry detection. A measurement does not upload.

#include "fp-device.h"
#include "fp-image-device.h"
#include "fp-image.h"
#include "fpi-assembling.h"
#include "fpi-context.h"
#include "fpi-image-device.h"
#include "fpi-image.h"
#include "fpi-ssm.h"
#include "glibconfig.h"
#include "gusb/gusb-device.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#define FP_COMPONENT "goodixtls55x4"

#include <glib.h>
#include <string.h>

#include "drivers_api.h"
#include "goodix.h"
#include "goodix55x4.h"
#include "goodix-existing-key.h"
#include "goodix_proto.h"

#include <math.h>

#define GOODIX55X4_WIDTH 108
#define GOODIX55X4_HEIGHT 88
#define GOODIX55X4_SCAN_WIDTH 108
#define GOODIX55X4_FRAME_SIZE (GOODIX55X4_WIDTH * GOODIX55X4_HEIGHT)
// For every 4 pixels there are 6 bytes and there are 8 extra start bytes and 5
// extra end
#define GOODIX55X4_RAW_FRAME_SIZE                                              \
  (GOODIX55X4_HEIGHT * GOODIX55X4_SCAN_WIDTH) / 4 * 6
#define GOODIX55X4_CAP_FRAMES 1 // Number of frames we capture per swipe

// Capture flow reverse-engineered from Lenovo's Windows driver (Wbdi.dll,
// LogicMilanFSeries.c / MilanFSer*.c / FpMcuCmd.c) for 27c6:55a4:
//  - the config is patched with this sensor's OTP calibration (tcode, FDT
//    delta, FDT offset) before upload;
//  - FDT (finger detect) thresholds are computed from live per-area readings
//    ("manual" FDT), so the MCU's finger-down event fires on a real touch;
//  - the image is read immediately on the finger-down event: ridges on this
//    sensor are only visible during the first moments of contact;
//  - finger-up thresholds come from the values in the finger-down event.
#define GOODIX55X4_FDT_AREAS 12
#define GOODIX55X4_FDT_LEN (GOODIX55X4_FDT_AREAS * 2)
#define GOODIX55X4_DEFAULT_TCODE 0x80
#define GOODIX55X4_DEFAULT_DELTA 0x15
// Image sensing time code. The OTP-calibrated value (0xf0 on the tested unit)
// overdrives the pixel amplifier when a moist fingertip couples strongly: the
// ridge valleys disappear (valley depth 0.04-0.09). 3/5 of it (0x90) kept them
// on the same finger minutes later: valley depth 0.10-0.13 at 0x90 vs 0.08 at
// 0xf0; enrollment 41/41 presses accepted (median 0.23) and 9/10 verifies
// matched, where 0xf0 had given 0/10. The signal amplitude scales with it.
#define GOODIX55X4_IMAGE_TCODE_NUM 3
#define GOODIX55X4_IMAGE_TCODE_DEN 5
#define GOODIX55X4_GATE_TCODE 0x90 // ridge gates below are for this tcode
// Ridge score (see frame_ridge_score), scaled by image tcode / 0x90: the first
// frame after the finger-down event is the clearest; ridges fade within ~100 ms
// of contact. Below the gates the user is asked to touch again (libfprint retry,
// shown by fprintd clients) instead of retrying silently.
#define GOODIX55X4_MIN_RIDGE_ENROLL 16.0
#define GOODIX55X4_MIN_RIDGE_VERIFY 14.0
// Ridge-flow coherence gates (see frame_coherence); the enroll gate keeps
// blotchy captures out of the template.
// Logged for diagnosis; gates disabled by default (clear and blotchy captures
// overlap: 0.60-0.79 vs 0.38-0.70 in labelled data).
#define GOODIX55X4_MIN_COHERENCE_ENROLL 0.0
#define GOODIX55X4_MIN_COHERENCE_VERIFY 0.0
// Valley depth gates (see frame_valley_depth). Labelled data: clear captures
// 0.105-0.25, sweat/pressure-filled captures 0.02-0.11 that matched neither
// the template nor each other. The enroll gate keeps them out of the template.
// At image tcode 0x90 clear captures are 0.19-0.31. A print enrolled from
// presses at 0.10-0.15 (median 0.18) never matched (best 183 in ~30 tries),
// one from presses at median 0.23 did; hence the stricter enroll gate.
#define GOODIX55X4_MIN_VALLEY_ENROLL 0.18
#define GOODIX55X4_MIN_VALLEY_VERIFY 0.10 // the one 0.09 verify capture failed to match
// Tuning without rebuilding: fprintd service environment variables
// GOODIX55X4_ENROLL_GATE, GOODIX55X4_VERIFY_GATE, GOODIX55X4_MATCH_THRESHOLD.
static double env_double(const char *name, double fallback) {
  const char *v = g_getenv(name);
  if (!v || !*v)
    return fallback;
  gchar *end = NULL;
  double d = g_ascii_strtod(v, &end);
  return (end && *end == '\0' && d >= 0 && d < 100000) ? d : fallback;
}
// Let a lifted finger clear the sensor before re-reading the FDT base.
#define GOODIX55X4_SETTLE_MS 250
#define GOODIX55X4_LAMP_RETRY_MS 50
#define GOODIX55X4_LAMP_RETRY_LIMIT (GOODIX_TIMEOUT / GOODIX55X4_LAMP_RETRY_MS)
// FDT base (sum of the 12 area readings): finger-free ~4200-4450 on this
// sensor, ~2650-2850 with a finger resting on it, 3000-3700 while lifting.
// After a lift it recovers within ~0.5 s from a short touch but takes seconds
// after a long press, and captures armed on a low base were poor.
//  - finger on the sensor: never arm (the finger would become "empty sensor");
//    wait for the lift, silently for verify (users lift and touch again after
//    a failed match), asking to lift only if it stays there;
//  - after a lift: wait (bounded, ~1.6 s) for a higher, steady base.
// The reference is kept per process and never follows the base down to a
// finger or lifting level (pkgrel 23 did, which broke finger detection after
// repeated quick touches).
#define GOODIX55X4_BASE_TYPICAL 4300
#define GOODIX55X4_BASE_MIN_PERCENT 94
#define GOODIX55X4_BASE_FINGER_PERCENT 80
#define GOODIX55X4_BASE_DRIFT_PERCENT 90 // of BASE_TYPICAL: lowest accepted reference
#define GOODIX55X4_BASE_RISE_PERCENT 102
#define GOODIX55X4_BASE_WAIT_READS 6
#define GOODIX55X4_ENROLL_LIFT_READS 4 // ~1.1 s before "remove finger" in enroll
#define GOODIX55X4_VERIFY_LIFT_READS 55 // ~15 s before "remove finger" in verify
#define GOODIX55X4_LIFT_WAIT_READS 20

typedef unsigned short Goodix55X4Pix;

struct _FpiDeviceGoodixTls55X4 {
  FpiDeviceGoodixTls parent;

  guint8 *otp;

  GSList *frames;

  guint8 config[256];
  guint16 fdt_delta;
  guint16 fdt_vals[GOODIX55X4_FDT_AREAS];
  guint16 event_vals[GOODIX55X4_FDT_AREAS];
  guint16 event_touch_flag;
  guint16 image_tcode;
  guint32 base_sum;
  guint32 base_max; // highest finger-free FDT base seen by this process
  guint32 base_prev; // previous base read in this scan (0: none yet)
  guint base_reads;
  guint finger_reads;
  gint64 armed_at;
  FpiSsm *scan_ssm;
  GSource *settle_source;
  int settle_state;
  gboolean deactivating;
  gboolean rearm_after_lift; // identify: unclear capture ignored, wait and re-arm
  gboolean lamp_on; // one on while this open is waiting; one off at close
  gboolean config_recovery_used; // one OTP read and 0x90 per open
  GSource *lamp_retry;
  guint lamp_retries;

  Goodix55X4Pix empty_img[GOODIX55X4_FRAME_SIZE];
};

G_DECLARE_FINAL_TYPE(FpiDeviceGoodixTls55X4, fpi_device_goodixtls55x4, FPI,
                         DEVICE_GOODIXTLS55X4, FpiDeviceGoodixTls);

G_DEFINE_TYPE(FpiDeviceGoodixTls55X4, fpi_device_goodixtls55x4,
              FPI_TYPE_DEVICE_GOODIXTLS);

static void goodix55X4_reset_state(FpiDeviceGoodixTls55X4 *self) {}

// ---- ACTIVE SECTION START ----

enum activate_states {
  ACTIVATE_CHECK_FW_VER,
  ACTIVATE_CHECK_PSK,
  ACTIVATE_NUM_STATES,
};

static void check_none(FpDevice *dev, gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void config_fix_checksum(guint8 *cfg) {
  guint16 sum = 0xA5A5;
  for (int i = 0; i < 254; i += 2)
    sum += cfg[i] | (cfg[i + 1] << 8);
  sum = 0x10000 - sum;
  cfg[254] = sum & 0xFF;
  cfg[255] = sum >> 8;
}

// Set a tag's 16-bit value inside the config section described by
// cfg[sect_byte] (offset) and cfg[sect_byte + 1] (size); entries are
// 4 bytes: tag (LE16), value (LE16). Mirrors Wbdi.dll 0x54db0.
static gboolean config_set_tag(guint8 *cfg, int sect_byte, guint16 tag,
                               guint16 value, gboolean keep_high) {
  int base = cfg[sect_byte], size = cfg[sect_byte + 1];
  for (int e = base; e + 3 < 256 && e < base + size; e += 4) {
    if ((cfg[e] | (cfg[e + 1] << 8)) == tag) {
      if (keep_high)
        value = ((cfg[e + 2] | (cfg[e + 3] << 8)) & 0xFF00) | value;
      cfg[e + 2] = value & 0xFF;
      cfg[e + 3] = value >> 8;
      return TRUE;
    }
  }
  return FALSE;
}

// OTP decoding from Wbdi.dll _MilanFSerGetTcodeAndDiffFromOtp (0x64530)
// and _MilanFSerGetFdtOffsetFromOtp (0x64370).
static gboolean load_config_from_otp(FpDevice *dev, guint8 *data, guint16 len,
                                     gpointer user_data, GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  guint16 tcode = GOODIX55X4_DEFAULT_TCODE, delta = GOODIX55X4_DEFAULT_DELTA;
  guint8 offset = 0;

  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return FALSE;
  }

  memcpy(self->config, goodix_55x4_config, sizeof(self->config));
  if (len >= 0x20 && data[0x16] != 0 && data[0x16] + data[0x17] == 0xFF) {
    guint8 v = data[0x16];
    tcode = ((v >> 4) + 1) << 4;
    delta = ((((v & 0xF) + 2) * 100) << 8) / tcode / 3 >> 4;
  } else {
    fp_warn("OTP calibration missing, using default tcode/delta");
  }
  if (len >= 0x20) {
    guint8 b = data[0x11];
    guint8 f0 = b & 3, f2 = (~b >> 2) & 3, f4 = (b >> 4) & 3;
    if (f0 == f4 || f0 == f2)
      offset = f0;
    else if (f4 == f2)
      offset = f4;
  }
  self->fdt_delta = delta;
  // GOODIX55X4_TCODE (experiment): image sensing time code for the image
  // section only; finger-detect thresholds keep the OTP-derived delta.
  guint16 default_tcode =
      MAX(0x30, tcode * GOODIX55X4_IMAGE_TCODE_NUM / GOODIX55X4_IMAGE_TCODE_DEN / 0x10 * 0x10);
  guint16 image_tcode = (guint16)env_double("GOODIX55X4_TCODE", default_tcode);
  if (image_tcode < 0x10 || image_tcode > 0x100)
    image_tcode = default_tcode;
  self->image_tcode = image_tcode;
  config_set_tag(self->config, 9, 0x5C, image_tcode, FALSE);
  // GOODIX55X4_FDT_DELTA (experiment): smaller = finger-down fires earlier in
  // the landing, before sweat/pressure fill the ridge valleys.
  guint16 trigger_delta = (guint16)env_double("GOODIX55X4_FDT_DELTA", delta);
  if (trigger_delta < 4 || trigger_delta > 0x7f)
    trigger_delta = delta;
  config_set_tag(self->config, 5, 0x82, (trigger_delta << 8) | 0x80, FALSE);
  if (offset > 0)
    config_set_tag(self->config, 5, 0x56, offset + 8, TRUE);
  config_fix_checksum(self->config);
  return TRUE;
}

static void check_firmware_version(FpDevice *dev, gchar *firmware,
                                   gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device firmware: \"%s\"", firmware);
  g_print("%s\n", firmware);

  // Universal Lenovo firmware reports GF3206/3208/3258/3268 variants.
  if (!g_str_has_prefix(firmware, "GF32") ||
      !strstr(firmware, "_RTSEC_APP_100")) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device firmware: \"%s\"", firmware);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_reset(FpDevice *dev, gboolean success, guint16 number,
                        gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to reset device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device reset number: %d", number);

  if (number != GOODIX_55X4_RESET_NUMBER) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device reset number: %d", number);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_preset_psk_read(FpDevice *dev, gboolean success,
                                  guint32 flags, guint8 *psk, guint16 length,
                                  gpointer user_data, GError *error) {
  GoodixExistingCredentials *credentials = NULL;
  const char *path = g_getenv (GOODIX_EXISTING_CREDENTIALS_ENV);
  const guint8 *expected = goodix_55x4_psk_0;

  /* Clear a previous activation's credentials before loading configuration. */
  g_object_set_data (G_OBJECT (dev), GOODIX_EXISTING_CREDENTIALS_DATA, NULL);
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }
  if (!success || flags != GOODIX_55X4_PSK_FLAGS ||
      length != sizeof(goodix_55x4_psk_0) || psk == NULL) {
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                         "Invalid device key-status reply");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }
  if (path == NULL) {
    fpi_ssm_mark_failed(user_data,
      g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
                          "Existing key file required for experimental capture"));
    return;
  }
  if (path != NULL) {
    if (!goodix_existing_credentials_load (path, &credentials, &error)) {
      fpi_ssm_mark_failed(user_data, error);
      return;
    }
    expected = credentials->status;
  }
  if (CRYPTO_memcmp (psk, expected, sizeof(goodix_55x4_psk_0)) != 0) {
    goodix_existing_credentials_free (credentials);
    g_set_error_literal (&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                         "Device key status does not match configured credentials");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }
  if (credentials)
    g_object_set_data_full (G_OBJECT (dev), GOODIX_EXISTING_CREDENTIALS_DATA,
                            credentials, goodix_existing_credentials_free);
  fpi_ssm_next_state(user_data);
}

static void check_idle(FpDevice *dev, gpointer user_data, GError *err) {

  if (err) {
    fpi_ssm_mark_failed(user_data, err);
    return;
  }
  fpi_ssm_next_state(user_data);
}
static void check_sleep_realtek(FpDevice *dev, gboolean success, gpointer user_data, GError *err) {

  if (err) {
    fpi_ssm_mark_failed(user_data, err);
    return;
  }
  if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to put into sleep mode (realtek)"));
    return;
  } else {
    g_print("Device is now on sleep\n");
  }
  fpi_ssm_next_state(user_data);
}
static void check_config_upload(FpDevice *dev, gboolean success,
                                gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to upload mcu config"));
  } else {
    fpi_ssm_next_state(user_data);
  }
}
static void check_powerdown_scan_freq(FpDevice *dev, gboolean success,
                                      gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to set powerdown freq"));
  } else {
    // goodix_send_mcu_get_pov_image(dev, check_mcu_pov_image, user_data);
  }
}

static void check_mcu_pov_image(FpDevice *dev, gboolean success,
                                gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
  } else if (!success) {
    fpi_ssm_mark_failed(user_data,
                        g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                    "failed to set powerdown freq"));
  } else {
    fpi_ssm_next_state(user_data);
  }
}

static void activate_run_state(FpiSsm *ssm, FpDevice *dev) {
  switch (fpi_ssm_get_cur_state(ssm)) {
  case ACTIVATE_CHECK_FW_VER:
    goodix_start_read_loop(dev);
    goodix_send_firmware_version(dev, check_firmware_version, ssm);
    break;
  case ACTIVATE_CHECK_PSK:
    goodix_send_preset_psk_read(dev, GOODIX_55X4_PSK_FLAGS, 32,
                                check_preset_psk_read, ssm);
    break;
  }
}

static void tls_activation_complete(FpDevice *dev, gpointer user_data,
                                    GError *error) {
  fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
}

static void activate_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  G_DEBUG_HERE();
  if (!error)
    goodix_tls(dev, tls_activation_complete, NULL);
  else {
    fp_err("failed during activation: %s (code: %d)", error->message,
           error->code);
    fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
  }
}

// ---- ACTIVE SECTION END ----

// -----------------------------------------------------------------------------

// ---- SCAN SECTION START ----

enum SCAN_STAGES {
  SCAN_STAGE_FDT_MANUAL,
  SCAN_STAGE_BACKGROUND,
  SCAN_STAGE_FDT_DOWN,
  SCAN_STAGE_GET_IMG,
  SCAN_STAGE_FDT_UP,
  SCAN_STAGE_WAIT_LIFT,
  SCAN_STAGE_DONE,
  SCAN_STAGE_NUM,
};

enum SLEEP_STAGES {
  SLEEP_STAGE_SWITCH_TO_SLEEP_MODE,
  SLEEP_STAGE_SWITCH_TO_SLEEP_MODE_REALTEK,
  SLEEP_STAGE_DEACTIVATE,
  SLEEP_STAGE_NUM,
};


static void check_none_cmd(FpDevice *dev, guint8 *data, guint16 len,
                           gpointer ssm, GError *err) {
  if (err) {
    g_print("CHECK NONE FAILED\n");
    fpi_ssm_mark_failed(ssm, err);
    return;
  }
  g_print("CHECK NONE SUCCESS\n");
  fpi_ssm_next_state(ssm);
}

static unsigned char get_pix(struct fpi_frame_asmbl_ctx *ctx,
                             struct fpi_frame *frame, unsigned int x,
                             unsigned int y) {
  return frame->data[x + y * GOODIX55X4_WIDTH];
}

// Bitdepth is 12, but we have to fit it in a byte
static unsigned char squash(int v) { return v / 16; }

static void decode_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                         const guint8 *raw_frame) {

  Goodix55X4Pix uncropped[GOODIX55X4_SCAN_WIDTH * GOODIX55X4_HEIGHT];
  Goodix55X4Pix *pix = uncropped;
  for (int i = 0; i < GOODIX55X4_RAW_FRAME_SIZE; i += 6) {
    const guint8 *chunk = raw_frame + i;
    *pix++ = ((chunk[0] & 0xf) << 8) + chunk[1];
    *pix++ = (chunk[3] << 4) + (chunk[0] >> 4);
    *pix++ = ((chunk[5] & 0xf) << 8) + chunk[2];
    *pix++ = (chunk[4] << 4) + (chunk[5] >> 4);
  }

  for (int y = 0; y != GOODIX55X4_HEIGHT; ++y) {
    for (int x = 0; x != GOODIX55X4_WIDTH; ++x) {
      const int idx = x + y * GOODIX55X4_SCAN_WIDTH;
      frame[x + y * GOODIX55X4_WIDTH] = uncropped[idx];
    }
  }
}
static int goodix_cmp_short(const void *a, const void *b) {
  return (int)(*(short *)a - *(short *)b);
}

static void rotate_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE]) {
  Goodix55X4Pix buff[GOODIX55X4_FRAME_SIZE];

  for (int y = 0; y != GOODIX55X4_HEIGHT; ++y) {
    for (int x = 0; x != GOODIX55X4_WIDTH; ++x) {
      buff[x * GOODIX55X4_WIDTH + y] = frame[x + y * GOODIX55X4_WIDTH];
    }
  }
  memcpy(frame, buff, GOODIX55X4_FRAME_SIZE);
}
static void squash_frame(Goodix55X4Pix *frame, guint8 *squashed) {
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    squashed[i] = squash(frame[i]);
  }
}
/**
 * @brief Squashes the 12 bit pixels of a raw frame into the 4 bit pixels used
 * by libfprint.
 * @details Borrowed from the elan driver. We reduce frames to
 * within the max and min.
 *
 * @param frame
 * @param squashed
 */
static void squash_frame_linear(Goodix55X4Pix *frame, guint8 *squashed) {
  Goodix55X4Pix min = 0xffff;
  Goodix55X4Pix max = 0;

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    const Goodix55X4Pix pix = frame[i];
    if (pix < min) {
      min = pix;
    }
    if (pix > max) {
      max = pix;
    }
  }

  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    const Goodix55X4Pix pix = frame[i];
    if (pix - min == 0 || max - min == 0) {
      squashed[i] = 0;
    } else {
      squashed[i] = (pix - min) * 0xff / (max - min);
    }
  }
}

/**
 * @brief Subtracts the background from the frame
 *
 * @param frame
 * @param background
 */
static gboolean
postprocess_frame(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                  Goodix55X4Pix background[GOODIX55X4_FRAME_SIZE]) {
  int sum = 0;
  for (int i = 0; i != GOODIX55X4_FRAME_SIZE; ++i) {
    Goodix55X4Pix *og_px = frame + i;
    Goodix55X4Pix bg_px = background[i];
    if (bg_px > *og_px) {
      *og_px = bg_px - *og_px;
    } else {
      *og_px -= bg_px;
    }

    sum += *og_px;
  }
  if (sum == 0) {
    fp_warn("frame darker than background, finger on scanner during "
            "calibration?");
  }
  return sum != 0;
}

static int reflect101(int i, int n) {
  while (i < 0 || i >= n)
    i = i < 0 ? -i : 2 * n - 2 - i;
  return i;
}

// Separable Gaussian matching OpenCV's GaussianBlur for float images
// (kernel size round(8 * sigma + 1) | 1, BORDER_REFLECT_101).
static void gauss_blur(const float *in, float *out, int w, int h, double sigma) {
  int ksize = ((int)lround(sigma * 8 + 1)) | 1, r = ksize / 2;
  double *k = g_new(double, ksize), sum = 0;
  for (int i = 0; i < ksize; i++) {
    double x = i - r;
    k[i] = exp(-x * x / (2 * sigma * sigma));
    sum += k[i];
  }
  for (int i = 0; i < ksize; i++)
    k[i] /= sum;
  float *tmp = g_new(float, w * h);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      double acc = 0;
      for (int i = 0; i < ksize; i++)
        acc += k[i] * in[y * w + reflect101(x + i - r, w)];
      tmp[y * w + x] = acc;
    }
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      double acc = 0;
      for (int i = 0; i < ksize; i++)
        acc += k[i] * tmp[reflect101(y + i - r, h) * w + x];
      out[y * w + x] = acc;
    }
  g_free(tmp);
  g_free(k);
}

static int cmp_float(const void *a, const void *b) {
  float fa = *(const float *)a, fb = *(const float *)b;
  return (fa > fb) - (fa < fb);
}

static float percentile(const float *v, int n, double pct) {
  float *c = g_memdup2(v, n * sizeof(float));
  qsort(c, n, sizeof(float), cmp_float);
  double pos = pct / 100.0 * (n - 1);
  int lo = (int)pos;
  float res = lo + 1 < n ? c[lo] + (c[lo + 1] - c[lo]) * (pos - lo) : c[lo];
  g_free(c);
  return res;
}

// Turn a raw 12-bit capture into the 8-bit image given to the matcher.
// Tuned offline on labelled raw captures (index vs middle/thumb):
//  1. signed background difference (contact lowers the reading);
//  2. remove the sensor's per-row stripe pattern;
//  3. local contrast normalisation (sigma 4) so ridges fill the 8-bit range;
//  4. non-contact areas set to neutral grey so finger outlines, which look
//     alike between fingers, don't produce matches.
static void normalize_frame(Goodix55X4Pix *frame, Goodix55X4Pix *background,
                            guint8 *out) {
  const int w = GOODIX55X4_WIDTH, h = GOODIX55X4_HEIGHT, n = w * h;
  float *d = g_new(float, n), *f = g_new(float, n), *b = g_new(float, n);
  float *hp = g_new(float, n), *sd = g_new(float, n);

  for (int i = 0; i < n; i++)
    d[i] = f[i] = (float)background[i] - (float)frame[i];

  gauss_blur(f, b, w, h, 3);
  for (int y = 0; y < h; y++) {
    double row = 0;
    for (int x = 0; x < w; x++)
      row += f[y * w + x] - b[y * w + x];
    row /= w;
    for (int x = 0; x < w; x++)
      f[y * w + x] -= row;
  }

  gauss_blur(f, b, w, h, 4);
  for (int i = 0; i < n; i++) {
    hp[i] = f[i] - b[i];
    f[i] = hp[i] * hp[i];
  }
  gauss_blur(f, sd, w, h, 4);
  for (int i = 0; i < n; i++)
    sd[i] = sqrt(sd[i]);
  float eps = percentile(sd, n, 50) * 0.3f;

  gauss_blur(d, b, w, h, 6);
  float contact = percentile(b, n, 95) * 0.5f;

  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int i = y * w + x;
      gboolean touched = TRUE;
      // 5x5 erosion of the contact mask (out-of-image pixels don't erode)
      for (int dy = -2; dy <= 2 && touched; dy++)
        for (int dx = -2; dx <= 2; dx++) {
          int yy = y + dy, xx = x + dx;
          if (yy >= 0 && yy < h && xx >= 0 && xx < w && !(b[yy * w + xx] > contact)) {
            touched = FALSE;
            break;
          }
        }
      double v = touched ? hp[i] / (sd[i] + eps) * 50 + 128 : 128;
      out[i] = CLAMP(lround(v), 0, 255);
    }

  g_free(d);
  g_free(f);
  g_free(b);
  g_free(hp);
  g_free(sd);
}

static void box_blur(const double *in, double *out, int w, int h, int r) {
  double *integral = g_new0(double, (w + 1) * (h + 1));
  for (int y = 0; y < h; y++) {
    double row = 0;
    for (int x = 0; x < w; x++) {
      row += in[y * w + x];
      integral[(y + 1) * (w + 1) + x + 1] = integral[y * (w + 1) + x + 1] + row;
    }
  }
  for (int y = 0; y < h; y++) {
    int y0 = MAX(y - r, 0), y1 = MIN(y + r + 1, h);
    for (int x = 0; x < w; x++) {
      int x0 = MAX(x - r, 0), x1 = MIN(x + r + 1, w);
      double sum = integral[y1 * (w + 1) + x1] - integral[y0 * (w + 1) + x1] -
                   integral[y1 * (w + 1) + x0] + integral[y0 * (w + 1) + x0];
      out[y * w + x] = sum / ((y1 - y0) * (x1 - x0));
    }
  }
  g_free(integral);
}

// Ridge detail: band-pass (3x3 minus 7x7 box blur) of the background-
// subtracted frame with each row's mean removed (sensor stripe pattern).
// Optionally also reports the touched share of the sensor (contact lowers
// readings by ~900 counts) and the ridge contrast inside the touched area, to
// tell a partial touch from a washed-out one.
#define GOODIX55X4_CONTACT_COUNTS 300
static double frame_ridge_score_ex(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                                   Goodix55X4Pix background[GOODIX55X4_FRAME_SIZE],
                                   double *contact_share, double *contact_ridge) {
  const int w = GOODIX55X4_WIDTH, h = GOODIX55X4_HEIGHT, margin = 4;
  double *sub = g_new(double, GOODIX55X4_FRAME_SIZE);
  double *fine = g_new(double, GOODIX55X4_FRAME_SIZE);
  double *coarse = g_new(double, GOODIX55X4_FRAME_SIZE);
  double sum_sq = 0, touched_sq = 0;
  int count = 0, touched = 0;

  for (int i = 0; i < GOODIX55X4_FRAME_SIZE; i++)
    sub[i] = (double)background[i] - (double)frame[i];
  box_blur(sub, fine, w, h, 1);
  box_blur(sub, coarse, w, h, 3);
  for (int y = margin; y < h - margin; y++) {
    double mean = 0;
    for (int x = margin; x < w - margin; x++)
      mean += fine[y * w + x] - coarse[y * w + x];
    mean /= w - 2 * margin;
    for (int x = margin; x < w - margin; x++) {
      double v = fine[y * w + x] - coarse[y * w + x] - mean;
      sum_sq += v * v;
      count++;
      if (coarse[y * w + x] > GOODIX55X4_CONTACT_COUNTS) {
        touched_sq += v * v;
        touched++;
      }
    }
  }
  g_free(sub);
  g_free(fine);
  g_free(coarse);
  if (contact_share)
    *contact_share = (double)touched / count;
  if (contact_ridge)
    *contact_ridge = touched ? sqrt(touched_sq / touched) : 0;
  return sqrt(sum_sq / count);
}

static double frame_ridge_score(Goodix55X4Pix frame[GOODIX55X4_FRAME_SIZE],
                                Goodix55X4Pix background[GOODIX55X4_FRAME_SIZE]) {
  return frame_ridge_score_ex(frame, background, NULL, NULL);
}

// Ridge-flow coherence of the normalized image (median over the touched area):
// ~0.7 for clear ridges; ~0.4-0.55 when sweat or heavy pressure fills the
// valleys and the image turns into blotches that don't match even each other.
static double frame_coherence(const guint8 *norm) {
  const int w = GOODIX55X4_WIDTH, h = GOODIX55X4_HEIGHT, n = w * h;
  float *f = g_new(float, n), *s = g_new(float, n);
  float *gxx = g_new(float, n), *gyy = g_new(float, n), *gxy = g_new(float, n);
  float *t = g_new(float, n);
  for (int i = 0; i < n; i++)
    f[i] = norm[i];
  gauss_blur(f, s, w, h, 2.0);
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      #define P(yy, xx) s[reflect101(yy, h) * w + reflect101(xx, w)]
      float gx = (P(y - 1, x + 1) + 2 * P(y, x + 1) + P(y + 1, x + 1)) -
                 (P(y - 1, x - 1) + 2 * P(y, x - 1) + P(y + 1, x - 1));
      float gy = (P(y + 1, x - 1) + 2 * P(y + 1, x) + P(y + 1, x + 1)) -
                 (P(y - 1, x - 1) + 2 * P(y - 1, x) + P(y - 1, x + 1));
      #undef P
      int i = y * w + x;
      gxx[i] = gx * gx;
      gyy[i] = gy * gy;
      gxy[i] = gx * gy;
    }
  gauss_blur(gxx, t, w, h, 6.0);
  memcpy(gxx, t, n * sizeof(float));
  gauss_blur(gyy, t, w, h, 6.0);
  memcpy(gyy, t, n * sizeof(float));
  gauss_blur(gxy, t, w, h, 6.0);
  memcpy(gxy, t, n * sizeof(float));

  int count = 0;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      gboolean inside = TRUE;
      // 9x9 erosion of the contact mask (normalize_frame sets 128 outside it)
      for (int dy = -4; dy <= 4 && inside; dy++)
        for (int dx = -4; dx <= 4; dx++) {
          int yy = y + dy, xx = x + dx;
          if (yy >= 0 && yy < h && xx >= 0 && xx < w && norm[yy * w + xx] == 128) {
            inside = FALSE;
            break;
          }
        }
      if (!inside)
        continue;
      int i = y * w + x;
      double d = gxx[i] - gyy[i];
      t[count++] = sqrt(d * d + 4.0 * gxy[i] * gxy[i]) / (gxx[i] + gyy[i] + 1e-6);
    }
  double result = count > 200 ? percentile(t, count, 50) : 0;
  g_free(f);
  g_free(s);
  g_free(gxx);
  g_free(gyy);
  g_free(gxy);
  g_free(t);
  return result;
}

// Valley depth: 1 - (10th percentile of contact level / local contact level)
// inside the touched area. Clear captures ~0.20; sweat- or pressure-filled
// valleys ~0.12 (the ridge pattern is physically missing).
static double frame_valley_depth(Goodix55X4Pix *frame, Goodix55X4Pix *background) {
  const int w = GOODIX55X4_WIDTH, h = GOODIX55X4_HEIGHT, n = w * h;
  float *d = g_new(float, n), *b = g_new(float, n), *r = g_new(float, n);
  for (int i = 0; i < n; i++)
    d[i] = (float)background[i] - (float)frame[i];
  gauss_blur(d, b, w, h, 6);
  float contact = percentile(b, n, 95) * 0.5f;
  int count = 0;
  for (int y = 4; y < h - 4; y++)
    for (int x = 4; x < w - 4; x++) {
      gboolean inside = TRUE;
      for (int dy = -4; dy <= 4 && inside; dy++)
        for (int dx = -4; dx <= 4; dx++)
          if (!(b[(y + dy) * w + x + dx] > contact)) {
            inside = FALSE;
            break;
          }
      if (inside)
        r[count++] = d[y * w + x] / MAX(b[y * w + x], 1.0f);
    }
  double depth = count > 200 ? 1.0 - percentile(r, count, 10) : 0;
  g_free(d);
  g_free(b);
  g_free(r);
  return depth;
}

static guint8 *fdt_payload(guint8 mode, const guint16 *words) {
  guint8 *p = g_malloc(2 + GOODIX55X4_FDT_LEN);
  p[0] = mode;
  p[1] = 1;
  for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++) {
    p[2 + 2 * i] = words[i] & 0xFF;
    p[3 + 2 * i] = words[i] >> 8;
  }
  return p;
}

static void parse_fdt_words(guint16 *out, const guint8 *data, guint16 len) {
  const guint8 *vals = data + len - GOODIX55X4_FDT_LEN;
  for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++)
    out[i] = vals[2 * i] | (vals[2 * i + 1] << 8);
}

static void on_settled(FpDevice *dev, gpointer ssm) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  self->settle_source = NULL;
  fpi_ssm_jump_to_state(ssm, self->settle_state);
}

// Delayed state change that deactivation can cancel.
static void jump_after_settle(FpDevice *dev, FpiSsm *ssm, int state) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (self->deactivating) {
    fpi_ssm_mark_completed(ssm);
    return;
  }
  self->settle_state = state;
  self->settle_source =
      fpi_device_add_timeout(dev, GOODIX55X4_SETTLE_MS, on_settled, ssm, NULL);
}

// A reply that arrives after deactivation started must not drive the scan
// any further (the device may already be asleep or closed).
static gboolean scan_stopped(FpDevice *dev, FpiSsm *ssm) {
  if (!FPI_DEVICE_GOODIXTLS55X4(dev)->deactivating)
    return FALSE;
  fpi_ssm_mark_completed(ssm);
  return TRUE;
}

// Ask the user to touch again (shown by pam_fprintd, noctalia, fprintd-enroll)
// rather than retrying silently. Enroll stays active and continues at
// enroll_state once the finger is off; verify ends and fprintd restarts it.
static void report_retry(FpDevice *dev, FpiSsm *ssm, FpDeviceRetry retry,
                         int enroll_state) {
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);
  // libfprint only allows the retry transition from the capture state.
  fpi_image_device_report_finger_status(img_dev, TRUE);
  if (fpi_device_get_current_action(dev) == FPI_DEVICE_ACTION_ENROLL) {
    fpi_image_device_retry_scan(img_dev, retry);
    fpi_ssm_jump_to_state(ssm, enroll_state);
  } else {
    fpi_ssm_mark_completed(ssm);
    fpi_image_device_retry_scan(img_dev, retry);
  }
}

static guint32 fdt_sum(FpiDeviceGoodixTls55X4 *self) {
  guint32 sum = 0;
  for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++)
    sum += self->fdt_vals[i];
  return sum;
}

static void on_config_recovery_uploaded(FpDevice *dev, gboolean success,
                                        gpointer user_data, GError *error) {
  FpiSsm *ssm = user_data;
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  if (self->deactivating) {
    if (error)
      g_error_free(error);
    fpi_ssm_mark_completed(ssm);
    return;
  }
  if (error) {
    fpi_ssm_mark_failed(ssm, error);
    return;
  }
  if (!success) {
    fpi_ssm_mark_failed(ssm, g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                         "failed to upload mcu config"));
    return;
  }
  g_print("Configuration uploaded; retrying detection\n");
  fpi_ssm_jump_to_state(ssm, SCAN_STAGE_FDT_MANUAL);
}

static void on_config_recovery_otp(FpDevice *dev, guint8 *data, guint16 len,
                                   gpointer user_data, GError *error) {
  FpiSsm *ssm = user_data;
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  if (!load_config_from_otp(dev, data, len, ssm, error))
    return;
  if (self->deactivating) {
    fpi_ssm_mark_completed(ssm);
    return;
  }
  g_print("Uploading calibrated Device Config\n");
  goodix_send_upload_config_mcu(dev, self->config, sizeof(self->config), NULL,
                                on_config_recovery_uploaded, ssm);
}

static gboolean fdt_read_ok(FpDevice *dev, FpiSsm *ssm, guint8 *data,
                            guint16 len, GError *err) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (err) {
    // The first detection command is the only stage that has been seen to
    // time out when the acknowledgement says the MCU has no config.
    if (fpi_ssm_get_cur_state(ssm) == SCAN_STAGE_FDT_MANUAL &&
        !self->config_recovery_used && !self->deactivating &&
        g_error_matches(err, G_IO_ERROR, G_IO_ERROR_TIMED_OUT) &&
        goodix_ack_had_no_config(dev)) {
      self->config_recovery_used = TRUE;
      g_print("Detection timed out without configuration; reading calibration\n");
      g_error_free(err);
      goodix_send_read_otp(dev, on_config_recovery_otp, ssm);
      return FALSE;
    }
    fpi_ssm_mark_failed(ssm, err);
    return FALSE;
  }
  if (scan_stopped(dev, ssm))
    return FALSE;
  if (len < GOODIX55X4_FDT_LEN) {
    fpi_ssm_mark_failed(ssm, fpi_device_error_new_msg(
                                 FP_DEVICE_ERROR_PROTO, "short FDT reply (%u)", len));
    return FALSE;
  }
  parse_fdt_words(self->fdt_vals, data, len);
  return TRUE;
}

static gboolean base_is_finger(FpiDeviceGoodixTls55X4 *self, guint32 sum) {
  guint32 ref = self->base_max ? self->base_max : GOODIX55X4_BASE_TYPICAL;
  return sum * 100 < ref * GOODIX55X4_BASE_FINGER_PERCENT;
}

static gboolean base_is_drift(guint32 sum) {
  return sum * 100 >= GOODIX55X4_BASE_TYPICAL * GOODIX55X4_BASE_DRIFT_PERCENT;
}

static void on_fdt_manual(FpDevice *dev, guint8 *data, guint16 len,
                          gpointer ssm, GError *err) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (!fdt_read_ok(dev, ssm, data, len, err))
    return;

  guint32 sum = fdt_sum(self);
  guint32 ref = self->base_max ? self->base_max : GOODIX55X4_BASE_TYPICAL;
  gboolean finger = base_is_finger(self, sum);
  gboolean low = sum * 100 < ref * GOODIX55X4_BASE_MIN_PERCENT;
  // Still recovering (e.g. right after a lift): don't arm on a moving base.
  gboolean rising = self->base_prev &&
                    sum * 100 > self->base_prev * GOODIX55X4_BASE_RISE_PERCENT;
  self->base_prev = sum;

  FpiDeviceAction action = fpi_device_get_current_action(dev);
  if (finger) {
    // Arming now would use the finger as "empty sensor": no touch would be
    // detected. Wait for the lift; the recovery wait starts over after it.
    self->finger_reads++;
    self->base_reads = 0;
    guint limit = action == FPI_DEVICE_ACTION_ENROLL ? GOODIX55X4_ENROLL_LIFT_READS
                                                     : GOODIX55X4_VERIFY_LIFT_READS;
    if (self->finger_reads < limit || action == FPI_DEVICE_ACTION_IDENTIFY) {
      jump_after_settle(dev, ssm, SCAN_STAGE_FDT_MANUAL);
      return;
    }
    self->finger_reads = 0;
    g_print("Finger still on the sensor, asking to remove it\n");
    report_retry(dev, ssm, FP_DEVICE_RETRY_REMOVE_FINGER, SCAN_STAGE_WAIT_LIFT);
    return;
  }
  self->finger_reads = 0;

  if ((low || rising) && self->base_reads < GOODIX55X4_BASE_WAIT_READS) {
    self->base_reads++;
    jump_after_settle(dev, ssm, SCAN_STAGE_FDT_MANUAL);
    return;
  }
  self->base_reads = 0;
  // Waited long enough: arm on this base, but only let the reference follow
  // it down if it is plausible drift of the finger-free level.
  if (low && base_is_drift(sum))
    self->base_max = sum;
  self->base_max = MAX(self->base_max, sum);
  self->base_sum = sum;
  fpi_ssm_next_state(ssm);
}

static void on_lift_check(FpDevice *dev, guint8 *data, guint16 len,
                          gpointer ssm, GError *err) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (!fdt_read_ok(dev, ssm, data, len, err))
    return;
  guint32 sum = fdt_sum(self);
  if (base_is_finger(self, sum) &&
      self->base_reads < GOODIX55X4_LIFT_WAIT_READS) {
    self->base_reads++;
    jump_after_settle(dev, ssm, SCAN_STAGE_WAIT_LIFT);
    return;
  }
  self->base_reads = 0;
  g_print("Finger lifted (FDT base %u)\n", sum);
  jump_after_settle(dev, ssm, SCAN_STAGE_DONE);
}

static void on_background_img(FpDevice *dev, guint8 *data, guint16 length,
                              gpointer ssm, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(ssm, error);
    return;
  }
  if (scan_stopped(dev, ssm))
    return;
  if (!data || (length != GOODIX55X4_RAW_FRAME_SIZE &&
                length != GOODIX55X4_RAW_FRAME_SIZE + 4)) {
    fpi_ssm_mark_failed(ssm, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                               "Unexpected Goodix image length"));
    return;
  }

  decode_frame(FPI_DEVICE_GOODIXTLS55X4(dev)->empty_img, data);
  fpi_ssm_next_state(ssm);
}

// Finger-down event: [type LE16][touch flag LE16][12 x FDT value LE16].
static void on_fdt_down(FpDevice *dev, guint8 *data, guint16 len,
                        gpointer ssm, GError *err) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (err) {
    fpi_ssm_mark_failed(ssm, err);
    return;
  }
  if (scan_stopped(dev, ssm))
    return;
  if (len >= GOODIX55X4_FDT_LEN + 2) {
    parse_fdt_words(self->event_vals, data, len);
    self->event_touch_flag = data[len - GOODIX55X4_FDT_LEN - 2] |
                             (data[len - GOODIX55X4_FDT_LEN - 1] << 8);
  } else {
    memcpy(self->event_vals, self->fdt_vals, sizeof(self->event_vals));
    self->event_touch_flag = 0xFFF;
  }
  g_print("Finger down (touch flag 0x%x, %" G_GINT64_FORMAT " ms after arming)\n",
          self->event_touch_flag,
          (g_get_monotonic_time() - self->armed_at) / 1000);
  if ((self->event_touch_flag & 0xFFF) == 0) {
    // No area crossed its threshold: the base drifted (e.g. recovering after
    // a lift). Windows treats this as invalid; re-measure.
    g_print("Spurious finger-down event, re-reading FDT base\n");
    jump_after_settle(dev, ssm, SCAN_STAGE_FDT_MANUAL);
    return;
  }
  fpi_ssm_next_state(ssm);
}

static void on_touch_img(FpDevice *dev, guint8 *data, guint16 len,
                         gpointer ssm, GError *err) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);
  if (err) {
    fpi_ssm_mark_failed(ssm, err);
    return;
  }
  if (scan_stopped(dev, ssm))
    return;
  if (!data || (len != GOODIX55X4_RAW_FRAME_SIZE &&
                len != GOODIX55X4_RAW_FRAME_SIZE + 4)) {
    fpi_ssm_mark_failed(ssm, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                               "Unexpected Goodix image length"));
    return;
  }


  Goodix55X4Pix raw[GOODIX55X4_FRAME_SIZE];
  decode_frame(raw, data);
  FpiDeviceAction action = fpi_device_get_current_action(dev);
  // With several prints enrolled fprintd authenticates via identify: same gates.
  gboolean authenticate =
      action == FPI_DEVICE_ACTION_VERIFY || action == FPI_DEVICE_ACTION_IDENTIFY;
  double tcode_scale = self->image_tcode ? (double)self->image_tcode / GOODIX55X4_GATE_TCODE : 1.0;
  double gate =
      action == FPI_DEVICE_ACTION_ENROLL
          ? env_double("GOODIX55X4_ENROLL_GATE", GOODIX55X4_MIN_RIDGE_ENROLL * tcode_scale)
      : authenticate
          ? env_double("GOODIX55X4_VERIFY_GATE", GOODIX55X4_MIN_RIDGE_VERIFY * tcode_scale)
          : 0;
  double coh_gate =
      action == FPI_DEVICE_ACTION_ENROLL
          ? env_double("GOODIX55X4_ENROLL_COHERENCE", GOODIX55X4_MIN_COHERENCE_ENROLL)
      : authenticate
          ? env_double("GOODIX55X4_VERIFY_COHERENCE", GOODIX55X4_MIN_COHERENCE_VERIFY)
          : 0;
  double ridge = frame_ridge_score(raw, self->empty_img);
  FpImage *img = fp_image_new(GOODIX55X4_WIDTH, GOODIX55X4_HEIGHT);
  normalize_frame(raw, self->empty_img, img->data);
  double coherence = frame_coherence(img->data);
  double valley = frame_valley_depth(raw, self->empty_img);
  double valley_gate =
      action == FPI_DEVICE_ACTION_ENROLL
          ? env_double("GOODIX55X4_ENROLL_VALLEY", GOODIX55X4_MIN_VALLEY_ENROLL)
      : authenticate
          ? env_double("GOODIX55X4_VERIFY_VALLEY", GOODIX55X4_MIN_VALLEY_VERIFY)
          : 0;
  gboolean usable = ridge >= gate && coherence >= coh_gate && valley >= valley_gate;

  if (!usable) {
    g_object_unref(img);
    if (action == FPI_DEVICE_ACTION_IDENTIFY) {
      // fprintd also identifies for its duplicate check before enrolling, where
      // a retry report is not known to be handled: ignore the capture instead,
      // wait for the lift and arm again.
      self->rearm_after_lift = TRUE;
      fpi_ssm_jump_to_state(ssm, SCAN_STAGE_FDT_UP);
      return;
    }
    // Light, partial, late or smudged contact. For enroll, wait for the lift first.
    report_retry(dev, ssm, FP_DEVICE_RETRY_GENERAL, SCAN_STAGE_FDT_UP);
    return;
  }

  fpi_image_device_image_captured(img_dev, img);
  fpi_ssm_next_state(ssm);
}

static void on_fdt_up(FpDevice *dev, guint8 *data, guint16 len,
                      gpointer ssm, GError *err) {
  if (err) {
    fpi_ssm_mark_failed(ssm, err);
    return;
  }
  if (scan_stopped(dev, ssm))
    return;
  g_print("Finger up\n");
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (self->rearm_after_lift) {
    self->rearm_after_lift = FALSE;
    self->base_reads = 0;
    self->finger_reads = 0;
    self->base_prev = 0;
    jump_after_settle(dev, ssm, SCAN_STAGE_FDT_MANUAL);
    return;
  }
  jump_after_settle(dev, ssm, SCAN_STAGE_DONE);
}

gboolean save_image_to_pgm2(guchar *data, const char *path) {
  FILE *fd = fopen(path, "w");
  size_t write_size = 7656;
  int r;

  if (!fd) {
    g_warning("could not open '%s' for writing: %d", path, errno);
    return FALSE;
  }

  r = fprintf(fd, "P2\n%d %d\n255\n", GOODIX55X4_WIDTH, GOODIX55X4_HEIGHT);
  if (r < 0) {
    fclose(fd);
    g_critical("pgm header write failed, error %d", r);
    return FALSE;
  }

  for (int i = 0; i < write_size; i += 1) {
    r = fprintf(fd, "%d\n", data[i]);
  }
  fclose(fd);
  g_debug("written to '%s'", path);

  return TRUE;
}

gboolean save_image_to_pgm(FpImage *img, const char *path) {
  FILE *fd = fopen(path, "w");
  size_t write_size;
  const guchar *data = fp_image_get_data(img, &write_size);
  int r;

  if (!fd) {
    g_warning("could not open '%s' for writing: %d", path, errno);
    return FALSE;
  }

  r = fprintf(fd, "P5 %d %d 255\n", fp_image_get_width(img),
              fp_image_get_height(img));
  if (r < 0) {
    fclose(fd);
    g_critical("pgm header write failed, error %d", r);
    return FALSE;
  }

  r = fwrite(data, 1, write_size, fd);
  if (r < write_size) {
    fclose(fd);
    g_critical("short write (%d)", r);
    return FALSE;
  }

  fclose(fd);
  g_debug("written to '%s'", path);

  return TRUE;
}

// Wake the desktop banner at the arm itself. A log consumer can see this
// line only after a buffered flush, which is too late for the 12-second wait.
static void signal_desktop(const char *event) {
  const char *path = g_getenv("GOODIX_ARM_FIFO");
  char buf[16];
  size_t len;
  int fd;
  ssize_t wrote;

  if (!path || !event)
    return;
  len = strlen(event);
  if (len == 0 || len + 1 >= sizeof(buf))
    return;
  memcpy(buf, event, len);
  buf[len] = '\n';
  fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return;
  wrote = write(fd, buf, len + 1);
  (void)wrote;
  close(fd);
}

static void send_finger_down(FpDevice *dev, FpiSsm *ssm) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  guint16 words[GOODIX55X4_FDT_AREAS];

  // MilanFSerCalcFdtDownBase: ((v >> 1) << 8) | 0x80 per area.
  for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++)
    words[i] = ((self->fdt_vals[i] >> 1) << 8) | 0x80;
  g_print("Waiting for finger down\n");
  fflush(stdout);
  signal_desktop("down");
  self->armed_at = g_get_monotonic_time();
  goodix_send_mcu_switch_to_fdt_down(dev, fdt_payload(0x0c, words),
                                     2 + GOODIX55X4_FDT_LEN, g_free,
                                     on_fdt_down, ssm);
}

static gboolean lamp_wait_stopped(FpDevice *dev, FpiSsm *ssm) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  if (self->scan_ssm != ssm)
    return TRUE;
  if (fpi_device_get_current_action(dev) == FPI_DEVICE_ACTION_CLOSE) {
    fpi_ssm_mark_completed(ssm);
    return TRUE;
  }
  return scan_stopped(dev, ssm);
}

static void retry_lamp_on(FpDevice *dev, gpointer ssm) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  self->lamp_retry = NULL;
  if (!lamp_wait_stopped(dev, ssm))
    fpi_ssm_jump_to_state(ssm, SCAN_STAGE_FDT_DOWN);
}

static void on_lamp_armed(FpDevice *dev, gpointer ssm, GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  if (lamp_wait_stopped(dev, ssm)) {
    g_clear_error(&error);
    return;
  }
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY)) {
    g_error_free(error);
    // Finger-down would also be dropped while another command is in flight.
    if (self->lamp_retry)
      return;
    if (self->lamp_retries >= GOODIX55X4_LAMP_RETRY_LIMIT) {
      fpi_ssm_mark_failed(ssm, g_error_new_literal(
          G_IO_ERROR, G_IO_ERROR_BUSY,
          "Command channel stayed busy while trying to turn on the lamp"));
      return;
    }
    self->lamp_retries++;
    self->lamp_retry = fpi_device_add_timeout(
        dev, GOODIX55X4_LAMP_RETRY_MS, retry_lamp_on, ssm, NULL);
    return;
  }
  if (error) {
    g_warning("Lamp on failed: %s", error->message);
    g_error_free(error);
  }
  send_finger_down(dev, ssm);
}

static void scan_run_state(FpiSsm *ssm, FpDevice *dev) {
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  guint16 words[GOODIX55X4_FDT_AREAS];

  switch (fpi_ssm_get_cur_state(ssm)) {
  case SCAN_STAGE_FDT_MANUAL:
    // Previous base with low byte 0x80 (FpMcuCmd.c _FpMcuSwitchToFdtMode, mode 3).
    for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++)
      words[i] = (self->fdt_vals[i] & 0xFF00) | 0x80;
    goodix_send_mcu_switch_to_fdt_mode(dev, fdt_payload(0x0d, words),
                                       2 + GOODIX55X4_FDT_LEN, g_free,
                                       on_fdt_manual, ssm);
    break;

  case SCAN_STAGE_BACKGROUND:
    goodix_tls_read_image(dev, on_background_img, ssm);
    break;

  case SCAN_STAGE_FDT_DOWN:
    // One on for this open. A second on while it is already on toggles it.
    if (!self->lamp_on) {
      goodix_send_lamp(dev, TRUE, &self->lamp_on, on_lamp_armed, ssm);
      break;
    }
    send_finger_down(dev, ssm);
    break;

  case SCAN_STAGE_GET_IMG:
    fpi_image_device_report_finger_status(img_dev, TRUE);
    goodix_tls_read_image(dev, on_touch_img, ssm);
    break;

  case SCAN_STAGE_FDT_UP:
    // Verify/identify end after one capture; libfprint deactivates then.
    if (fpi_device_get_current_action(dev) != FPI_DEVICE_ACTION_ENROLL &&
        !self->rearm_after_lift) {
      fpi_ssm_jump_to_state(ssm, SCAN_STAGE_DONE);
      break;
    }
    // MilanFSerCalcFdtUpBase: touched areas ((v >> 1) + delta), others delta - 2.
    for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++) {
      if ((self->event_touch_flag >> i) & 1)
        words[i] = (((self->event_vals[i] >> 1) + self->fdt_delta) << 8) | 0x80;
      else
        words[i] = ((self->fdt_delta - 2) << 8) | 0x80;
    }
    g_print("Waiting for finger up\n");
    fflush(stdout);
    signal_desktop("up");
    goodix_send_mcu_switch_to_fdt_up(dev, fdt_payload(0x0e, words),
                                     2 + GOODIX55X4_FDT_LEN, g_free, on_fdt_up,
                                     ssm);
    break;

  case SCAN_STAGE_WAIT_LIFT:
    for (int i = 0; i < GOODIX55X4_FDT_AREAS; i++)
      words[i] = (self->fdt_vals[i] & 0xFF00) | 0x80;
    goodix_send_mcu_switch_to_fdt_mode(dev, fdt_payload(0x0d, words),
                                       2 + GOODIX55X4_FDT_LEN, g_free,
                                       on_lift_check, ssm);
    break;

  case SCAN_STAGE_DONE:
    // Finish this scan before the finger-off report starts the next one.
    fpi_ssm_mark_completed(ssm);
    fpi_image_device_report_finger_status(img_dev, FALSE);
    break;
  }
}

static void sleep_run_state(FpiSsm *ssm, FpDevice *dev) {
  FpImageDevice *img_dev = FP_IMAGE_DEVICE(dev);

  switch (fpi_ssm_get_cur_state(ssm)) {
  case SLEEP_STAGE_SWITCH_TO_SLEEP_MODE:
    goodix_reset_state(dev);
    g_print("SWITCH TO SLEEP MODE\n");
    goodix_send_mcu_switch_to_sleep_mode(dev, 20, check_idle, ssm);

    break;
  case SLEEP_STAGE_SWITCH_TO_SLEEP_MODE_REALTEK:
    g_print("SWITCH TO SLEEP MODE REALTEK\n");
    goodix_send_mcu_switch_to_sleep_mode_realtek(dev, 0x6c, check_sleep_realtek, ssm);
    break;
  case SLEEP_STAGE_DEACTIVATE:
    g_print("Deactivated\n");
    goodix_reset_state(dev);
//    goodix_cancel_receive(dev);
    GError *error = NULL;
    goodix_shutdown_tls(dev, &error);
    goodix55X4_reset_state(FPI_DEVICE_GOODIXTLS55X4(img_dev));
    fpi_image_device_deactivate_complete(img_dev, error);
    break;
  }  
}

static void scan_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);
  if (self->scan_ssm == ssm) {
    g_clear_pointer(&self->lamp_retry, g_source_destroy);
    self->scan_ssm = NULL;
  }
  if (error) {
    fp_err("failed to scan: %s (code: %d)", error->message, error->code);
    if (self->deactivating)
      g_error_free(error);
    else
      fpi_image_device_session_error(FP_IMAGE_DEVICE(dev), error);
    return;
  }
  g_print("finished scan!");
  fp_dbg("finished scan");
}

static void sleep_complete(FpiSsm *ssm, FpDevice *dev, GError *error) {
  if (error) {
    fp_err("failed to sleep: %s (code: %d)", error->message, error->code);
    goodix_reset_state(dev);
    goodix_cancel_receive(dev);
    goodix_shutdown_tls(dev, NULL);
    goodix55X4_reset_state(FPI_DEVICE_GOODIXTLS55X4(dev));
    fpi_image_device_deactivate_complete(FP_IMAGE_DEVICE(dev), error);
    return;
  }
  g_print("finished sleep!");
  fp_dbg("finished sleep");
}

static void scan_start(FpiDeviceGoodixTls55X4 *dev) {
  dev->lamp_retries = 0;
  dev->rearm_after_lift = FALSE;
  dev->base_reads = 0;
  dev->finger_reads = 0;
  dev->base_prev = 0;
  dev->scan_ssm = fpi_ssm_new(FP_DEVICE(dev), scan_run_state, SCAN_STAGE_NUM);
  fpi_ssm_start(dev->scan_ssm, scan_complete);
}

static void sleep_start(FpDevice *dev, gpointer user_data) {
  fpi_ssm_start(fpi_ssm_new(dev, sleep_run_state, SLEEP_STAGE_NUM),
                sleep_complete);
}

// ---- SCAN SECTION END ----

// ---- DEV SECTION START ----

static void dev_init(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);
  GError *error = NULL;

  self->lamp_on = FALSE;
  self->lamp_retries = 0;
  if (!goodix_dev_init(dev, &error) && error == NULL)
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Failed to claim the fingerprint reader");

  fpi_image_device_open_complete(img_dev, error);
}

static void finish_close(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  GError *error = NULL;

  if (!goodix_dev_deinit(dev, &error) && error == NULL)
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Failed to release the fingerprint reader");

  fpi_image_device_close_complete(img_dev, error);
}

static void finish_close_later(FpDevice *dev, gpointer user_data) {
  (void)user_data;
  finish_close(FP_IMAGE_DEVICE(dev));
}

// One off when this open ends. Deactivate is only the end of one try;
// fprintd keeps the device open and starts the next try itself.
// The lamp reply is still inside the USB read, so the interface is released
// on the next turn. Releasing it here frees the packet buffer twice.
static void on_lamp_closed(FpDevice *dev, gpointer user_data, GError *error) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(dev);

  (void)user_data;
  if (error) {
    g_warning("Lamp off failed: %s", error->message);
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
      self->lamp_on = FALSE;
    g_error_free(error);
  } else {
    self->lamp_on = FALSE;
  }
  fpi_device_add_timeout(dev, 0, finish_close_later, NULL, NULL);
}

static void dev_deinit(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);

  if (self->lamp_retry && self->scan_ssm)
    fpi_ssm_mark_completed(self->scan_ssm);

  if (self->lamp_on) {
    goodix_send_lamp(dev, FALSE, NULL, on_lamp_closed, NULL);
    return;
  }

  finish_close(img_dev);
}

static void dev_activate(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);
  self->deactivating = FALSE;
  self->config_recovery_used = FALSE;

  fpi_ssm_start(fpi_ssm_new(dev, activate_run_state, ACTIVATE_NUM_STATES),
                activate_complete);
}

static void dev_change_state(FpImageDevice *img_dev,
                             FpiImageDeviceState state) {
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);
  G_DEBUG_HERE();

  switch (state) { 
    case FPI_IMAGE_DEVICE_STATE_AWAIT_FINGER_ON: {
      scan_start(self);
      break;
    }
  }
}


static void dev_deactivate(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  FpiDeviceGoodixTls55X4 *self = FPI_DEVICE_GOODIXTLS55X4(img_dev);
  self->deactivating = TRUE;
  if (self->settle_source || self->lamp_retry) {
    // The scan was only waiting on a timer. Completion cancels a lamp retry.
    g_clear_pointer(&self->settle_source, g_source_destroy);
    if (self->scan_ssm)
      fpi_ssm_mark_completed(self->scan_ssm);
  }
  fpi_device_add_timeout(dev, 250, sleep_start, NULL, NULL);
}

// ---- DEV SECTION END ----

static void fpi_device_goodixtls55x4_init(FpiDeviceGoodixTls55X4 *self) {
  self->frames = g_slist_alloc();
  // Default FDT base before the first manual reading (upstream 55x4 values).
  const guint16 defaults[GOODIX55X4_FDT_AREAS] = {0x1280, 0xaf80, 0x9a80, 0x8780, 0x1280, 0xa880,
                                                  0x9580, 0x8180, 0x1280, 0xa780, 0x9880, 0x8480};
  memcpy(self->fdt_vals, defaults, sizeof(defaults));
  self->fdt_delta = GOODIX55X4_DEFAULT_DELTA;
}

static void
fpi_device_goodixtls55x4_class_init(FpiDeviceGoodixTls55X4Class *class) {
  FpiDeviceGoodixTlsClass *gx_class = FPI_DEVICE_GOODIXTLS_CLASS(class);
  FpDeviceClass *dev_class = FP_DEVICE_CLASS(class);
  FpImageDeviceClass *img_dev_class = FP_IMAGE_DEVICE_CLASS(class);

  gx_class->interface = GOODIX_55X4_INTERFACE;
  gx_class->ep_in = GOODIX_55X4_EP_IN;
  gx_class->ep_out = GOODIX_55X4_EP_OUT;

  dev_class->id = "goodixtls55x4";
  dev_class->full_name = "Goodix TLS Fingerprint Sensor 55X4";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  // Small 108x88 sensor: each frame covers ~5x4 mm of the finger, and a verify
  // matches if any enrolled frame overlaps enough. Offline (labelled taps):
  // 10 frames 43%, 21 frames 58%, 36 frames with varied placement 90% genuine
  // matches, other fingers still rejected at threshold 200.
  dev_class->nr_enroll_stages = 40;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  // libfprint's activity-time "overheat" model disconnected the sensor during
  // normal enroll retries; this capacitive sensor doesn't need it.
  dev_class->temp_hot_seconds = -1;

  // TODO
  // labelled raw data: other fingers <= 163, own finger mostly > 400
  img_dev_class->bz3_threshold = (gint)env_double("GOODIX55X4_MATCH_THRESHOLD", 200);
  img_dev_class->algorithm = FPI_DEVICE_ALGO_SIGFM;
  img_dev_class->img_width = GOODIX55X4_WIDTH;
  img_dev_class->img_height = GOODIX55X4_HEIGHT;

  img_dev_class->img_open = dev_init;
  img_dev_class->img_close = dev_deinit;
  img_dev_class->activate = dev_activate;
  img_dev_class->change_state = dev_change_state;
  img_dev_class->deactivate = dev_deactivate;

  fpi_device_class_auto_initialize_features(dev_class);
}
