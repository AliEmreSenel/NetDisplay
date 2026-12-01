// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_CONTROL_PROTO_H
#define NETDISPLAY_CONTROL_PROTO_H

#include <stdint.h>

#define NDC_MAGIC 0x4e444333u      /* NDC3 */
#define NDC_DISC_MAGIC 0x4e444344u /* NDCD */
#define NDC_VERSION 7u
#define NDC_DEFAULT_PORT 5001u
#define NDC_DEFAULT_VIDEO_PORT 5000u
#define NDC_MAX_PAYLOAD 512u
#define NDC_MAX_DISPLAYS 8u
#define NDC_NAME_MAX 64u
#define NDC_NONCE_SIZE 16u
#define NDC_AUTH_SIZE 32u
#define NDC_SALT_SIZE 16u
#define NDC_SHARE_SIZE 32u
/* A sealed message carries its real type and a Poly1305 tag. */
#define NDC_SEAL_OVERHEAD 18u
#define NDC_MAX_WIRE (NDC_MAX_PAYLOAD + NDC_SEAL_OVERHEAD)

#define NDC_FLAG_WANT_INPUT (1u << 0)
#define NDC_FLAG_INPUT_ALLOWED (1u << 0)
#define NDC_FLAG_FRAME_ENCRYPT (1u << 1)
#define NDC_FLAG_AUTH_REQUIRED (1u << 2)
#define NDC_FLAG_PASSWORD (1u << 3)
/* With zero displays and no codecs, request a standalone network test. */
#define NDC_FLAG_NETWORK_TEST (1u << 4)
#define NDC_FLAG_POWER_INFO (1u << 5)
/* Optional v6 extension: direct multitouch, acknowledged only when available. */
#define NDC_FLAG_TOUCHSCREEN (1u << 6)
/* Optional v6 extension: bounded prediction-aware decode and ND02 video. */
#define NDC_FLAG_PREDICTED_VIDEO (1u << 7)
/* Optional v7 extension: the receiver announces each input device with a
 * stable id and full capabilities, and the source mirrors the devices its
 * rules accept. Granted only together with NDC_FLAG_INPUT_ALLOWED. */
#define NDC_FLAG_INPUT_DEVICES (1u << 8)
/* Compatibility name for protocol-v5 implementations predating passwords. */
#define NDC_FLAG_HAVE_PSK NDC_FLAG_AUTH_REQUIRED

#define NDC_CODEC_H264 (1u << 0)
#define NDC_CODEC_HEVC (1u << 1)
#define NDC_CODEC_AV1  (1u << 2)
#define NDC_CODEC_ALL  (NDC_CODEC_H264 | NDC_CODEC_HEVC | NDC_CODEC_AV1)

enum ndc_video_codec {
  NDC_VIDEO_H264 = 1,
  NDC_VIDEO_HEVC = 2,
  NDC_VIDEO_AV1 = 3,
};

static inline uint32_t ndc_codec_bit(uint16_t codec) {
  switch (codec) {
  case NDC_VIDEO_H264: return NDC_CODEC_H264;
  case NDC_VIDEO_HEVC: return NDC_CODEC_HEVC;
  case NDC_VIDEO_AV1: return NDC_CODEC_AV1;
  default: return 0;
  }
}

static inline const char *ndc_codec_name(uint16_t codec) {
  switch (codec) {
  case NDC_VIDEO_H264: return "H.264";
  case NDC_VIDEO_HEVC: return "HEVC";
  case NDC_VIDEO_AV1: return "AV1";
  default: return "unknown";
  }
}

#define NDC_DISPLAY_HAS_DPMS (1u << 0)
#define NDC_DISPLAY_HAS_BRIGHTNESS (1u << 1)
#define NDC_DISPLAY_DPMS_ON (1u << 2)

#define NDC_DEV_KBM 1u
#define NDC_DEV_TOUCHPAD 2u
#define NDC_DEV_TOUCHSCREEN 3u

enum ndc_type {
  NDC_HELLO = 1,
  NDC_WELCOME = 2,
  NDC_INPUT = 3,
  NDC_PING = 4,
  NDC_PONG = 5,
  NDC_STOP = 6,
  NDC_READY = 7,
  NDC_DISPLAY_STATE = 8,
  NDC_CHALLENGE = 9,
  NDC_AUTH = 10,
  NDC_DISPLAY = 11,
  NDC_STREAM = 12,
  NDC_STREAM_READY = 13,
  NDC_REJECT = 14,
  NDC_TEST_PORT = 15,
  NDC_TEST_READY = 16,
  NDC_TEST_DONE = 17,
  NDC_TEST_REPORT = 18,
  NDC_POWER_BEGIN = 19,
  NDC_POWER_DEVICE = 20,
  NDC_POWER_PROPERTY = 21,
  NDC_POWER_END = 22,
  /* Outer type of every message after an authenticated handshake. */
  NDC_SEALED = 23,
  /* NDC_FLAG_INPUT_DEVICES sessions only. */
  NDC_INPUT_RECEIVER = 24,
  NDC_INPUT_DEVICE = 25,
  NDC_INPUT_AXIS = 26,
  NDC_INPUT_REMOVE = 27,
  NDC_INPUT_EVENTS = 28,
  NDC_INPUT_STATUS = 29,
  NDC_INPUT_OUTPUT = 30,
  NDC_INPUT_EFFECT = 31,
};

enum ndc_discovery_type {
  NDC_DISCOVER = 1,
  NDC_OFFER = 2,
};

struct __attribute__((packed)) ndc_hdr {
  uint32_t magic;
  uint16_t version;
  uint16_t type;
  uint32_t length;
};

/* Receiver -> source. Fixed capability request only. No command/string field.
 */
struct __attribute__((packed)) ndc_hello {
  uint32_t flags;
  uint16_t display_count;
  uint16_t reserved;
  uint32_t video_codecs; /* NDC_CODEC_* hardware-decode capabilities */
  uint8_t nonce[NDC_NONCE_SIZE];
};

/* Source -> receiver. With authentication, share is the source's
 * password-authenticated key exchange element and salt is the password
 * salt (zero for a PSK). Both are zero without authentication. */
struct __attribute__((packed)) ndc_challenge {
  uint32_t flags;
  uint8_t nonce[NDC_NONCE_SIZE];
  uint8_t salt[NDC_SALT_SIZE];
  uint8_t share[NDC_SHARE_SIZE];
};

/* Receiver -> source: the receiver's key exchange element and its key
 * confirmation. The source answers with ndc_auth_reply. */
struct __attribute__((packed)) ndc_auth {
  uint8_t share[NDC_SHARE_SIZE];
  uint8_t proof[NDC_AUTH_SIZE];
};

struct __attribute__((packed)) ndc_auth_reply {
  uint8_t proof[NDC_AUTH_SIZE];
};

struct __attribute__((packed)) ndc_display {
  uint32_t display_id;
  uint16_t width;
  uint16_t height;
  uint16_t refresh_hz;
  uint16_t reserved;
  char connector[NDC_NAME_MAX];
};

/* Source -> receiver. One follows for every advertised display. */
struct __attribute__((packed)) ndc_stream {
  uint32_t display_id;
  uint64_t stream_id;
  uint16_t video_port;
  uint16_t width;
  uint16_t height;
  uint16_t refresh_hz;
  char output[NDC_NAME_MAX];
};

struct __attribute__((packed)) ndc_stream_ready {
  uint32_t display_id;
};

/* Source -> receiver. Session-wide negotiated capabilities. */
struct __attribute__((packed)) ndc_welcome {
  uint32_t flags;
  uint16_t display_count;
  uint16_t video_codec; /* enum ndc_video_codec */
};

struct __attribute__((packed)) ndc_input {
  uint8_t device;
  uint8_t reserved0;
  uint16_t type;
  uint16_t code;
  uint16_t reserved1;
  int32_t value;
};

/* Per-device input (NDC_FLAG_INPUT_DEVICES). Ids are RFC 9562 version-8
 * UUIDs. Bitmaps are byte arrays where bit n is bit n % 8 of byte n / 8;
 * their sizes are fixed here, independent of the host's kernel headers. */
#define NDC_UUID_SIZE 16u
#define NDC_INPUT_NAME_MAX 80u
#define NDC_INPUT_MAX_DEVICES 64u
#define NDC_INPUT_MAX_AXES 64u
#define NDC_INPUT_MAX_EVENTS 63u
#define NDC_INPUT_PROP_BITS 32u
#define NDC_INPUT_EV_BITS 32u
#define NDC_INPUT_KEY_BITS 768u
#define NDC_INPUT_REL_BITS 16u
#define NDC_INPUT_ABS_BITS 64u
#define NDC_INPUT_MSC_BITS 8u
#define NDC_INPUT_SW_BITS 24u
#define NDC_INPUT_LED_BITS 16u
#define NDC_INPUT_FF_BITS 128u

/* Receiver -> source, once per session before any device. A stable id for
 * the receiver machine, which source rules can match. */
struct __attribute__((packed)) ndc_input_receiver {
  uint8_t uuid[NDC_UUID_SIZE];
};

/* Receiver -> source. handle names the device for the rest of the session,
 * and axis_count NDC_INPUT_AXIS messages for it follow immediately. uuid is
 * derived from the device's hardware ids, never from where it is plugged
 * in. sw_state holds the current switch positions. */
struct __attribute__((packed)) ndc_input_device {
  uint16_t handle;
  uint16_t bustype, vendor, product, version;
  uint16_t ff_effects;
  uint8_t axis_count;
  uint8_t reserved;
  uint8_t uuid[NDC_UUID_SIZE];
  char name[NDC_INPUT_NAME_MAX];
  uint8_t props[NDC_INPUT_PROP_BITS / 8];
  uint8_t ev[NDC_INPUT_EV_BITS / 8];
  uint8_t key[NDC_INPUT_KEY_BITS / 8];
  uint8_t rel[NDC_INPUT_REL_BITS / 8];
  uint8_t abs[NDC_INPUT_ABS_BITS / 8];
  uint8_t msc[NDC_INPUT_MSC_BITS / 8];
  uint8_t sw[NDC_INPUT_SW_BITS / 8];
  uint8_t led[NDC_INPUT_LED_BITS / 8];
  uint8_t ff[NDC_INPUT_FF_BITS / 8];
  uint8_t sw_state[NDC_INPUT_SW_BITS / 8];
};

/* Receiver -> source: the range and current value of one absolute axis. */
struct __attribute__((packed)) ndc_input_axis {
  uint16_t handle;
  uint16_t code;
  int32_t value, minimum, maximum, fuzz, flat, resolution;
};

struct __attribute__((packed)) ndc_input_remove {
  uint16_t handle;
};

struct __attribute__((packed)) ndc_input_event {
  uint16_t type;
  uint16_t code;
  int32_t value;
};

/* Receiver -> source: count events of one device, normally one evdev frame
 * ending in SYN_REPORT. Only the first count entries are sent. */
struct __attribute__((packed)) ndc_input_events {
  uint16_t handle;
  uint16_t count;
  struct ndc_input_event events[NDC_INPUT_MAX_EVENTS];
};

#define NDC_INPUT_ACCEPTED (1u << 0)
#define NDC_INPUT_NO_GRAB (1u << 1)
/* Source -> receiver: the source's decision for a device. The receiver
 * sends events only for accepted devices, and grabs only those without
 * NDC_INPUT_NO_GRAB; every other device keeps working on the receiver. */
struct __attribute__((packed)) ndc_input_status {
  uint16_t handle;
  uint16_t flags;
};

/* Source -> receiver: an EV_LED or EV_FF event for the real device. EV_FF
 * codes below FF_GAIN are effect ids from NDC_INPUT_EFFECT. */
struct __attribute__((packed)) ndc_input_output {
  uint16_t handle;
  uint16_t reserved;
  struct ndc_input_event event;
};

/* Source -> receiver: uploads a force-feedback effect, or erases it when
 * type is 0. params holds the type-specific part of struct ff_effect as its
 * leading 16-bit fields, in order. */
struct __attribute__((packed)) ndc_input_effect {
  uint16_t handle;
  int16_t id;
  uint16_t type;
  uint16_t direction;
  uint16_t trigger_button, trigger_interval;
  uint16_t replay_length, replay_delay;
  uint16_t params[12];
};

/* Source -> receiver. Brightness is expressed as hundredths of one percent,
 * so 0 is dark and 10000 is the source panel's maximum. */
struct __attribute__((packed)) ndc_display_state {
  uint32_t flags;
  uint32_t brightness;
};

/* UDP discovery on the control port. A receiver broadcasts DISCOVER and a
 * source replies OFFER to the packet source address. TCP then carries the
 * actual control session. */
struct __attribute__((packed)) ndc_discovery {
  uint32_t magic;
  uint16_t version;
  uint16_t type;
  uint32_t nonce;
  uint16_t tcp_port;
  uint16_t reserved;
};

#endif
