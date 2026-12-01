// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_INPUT_RECEIVER_H
#define NETDISPLAY_INPUT_RECEIVER_H
#include "control_proto.h"
#include "input_device.h"
#include <linux/input.h>
#include <pthread.h>
#include <stdatomic.h>
#include <termios.h>

#define ND_INPUT_MAX_DEVICES NDC_INPUT_MAX_DEVICES
struct nd_input_keys {
  unsigned char down[KEY_CNT];
};
struct nd_input_state {
  unsigned short held[2][KEY_CNT];
  unsigned escape_count;
};
/* 1 = forward transition, 0 = ignore, 2 = local quit. */
int nd_input_key(struct nd_input_state *state, struct nd_input_keys *device,
                 unsigned cls, int keyboard, unsigned code, int value);

struct nd_input_terminal {
  int fd, active;
  struct termios saved;
};
int nd_input_terminal_enter(struct nd_input_terminal *terminal, int fd);
void nd_input_terminal_restore(struct nd_input_terminal *terminal);

struct nd_channel;
struct nd_input_dev;
struct nd_input_context {
  pthread_mutex_t send_mutex;
  pthread_cond_t changed;
  pthread_t thread, owner;
  _Atomic int running, quit;
  /* Sends are made with send_mutex held; NULL when no session is active. */
  struct nd_channel *channel;
  int forward, devices, grab, prompting, paused, started;
  unsigned generation;
  struct nd_input_terminal terminal;
  /* Guarded by send_mutex. */
  struct nd_input_dev *devs;
  uint16_t next_handle;
  uint8_t receiver[NDC_UUID_SIZE];
  const struct nd_input_rules *rules;
};
/* rules, which may be NULL, decide what this receiver sends at all; they
 * must outlive the context. */
int nd_input_start(struct nd_input_context *ctx, int grab,
                   const struct nd_input_rules *rules);
/* devices selects per-device forwarding (NDC_FLAG_INPUT_DEVICES) instead of
 * the merged keyboard/mouse and touchpad devices. */
void nd_input_session(struct nd_input_context *ctx, struct nd_channel *channel,
                      int forward, int devices);
/* Applies NDC_INPUT_STATUS, NDC_INPUT_OUTPUT or NDC_INPUT_EFFECT from the
 * source. -1 means the message was malformed. */
int nd_input_output(struct nd_input_context *ctx, uint16_t type,
                    const void *payload, uint32_t len);
void nd_input_prompt(struct nd_input_context *ctx, int prompting);
void nd_input_stop(struct nd_input_context *ctx);
#endif
