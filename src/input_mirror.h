// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_INPUT_MIRROR_H
#define NETDISPLAY_INPUT_MIRROR_H
/* Source side of per-device input: server.conf rules decide what each
 * receiver device may do, and accepted devices are recreated through uinput
 * with their own capabilities and ids. */
#include "control_proto.h"
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

/* input_device=[<receiver>/]<device> allow|deny [drop=NAME,...] [grab=0|1]
 * Either id may be *. The most specific rule wins (device id over receiver
 * id), and the last one among equals. Devices no rule matches are allowed
 * whole. */
struct nd_input_rule {
  char match[2 * 37 + 2];
  uint8_t receiver[NDC_UUID_SIZE], device[NDC_UUID_SIZE];
  unsigned char any_receiver, any_device, deny, no_grab;
  uint32_t drop_types;
  uint8_t drop_key[NDC_INPUT_KEY_BITS / 8], drop_rel[NDC_INPUT_REL_BITS / 8],
      drop_abs[NDC_INPUT_ABS_BITS / 8], drop_msc[NDC_INPUT_MSC_BITS / 8],
      drop_sw[NDC_INPUT_SW_BITS / 8], drop_led[NDC_INPUT_LED_BITS / 8];
};
struct nd_input_rules {
  struct nd_input_rule *rules;
  size_t count;
};
int nd_input_rule_parse(struct nd_input_rules *rules, const char *value,
                        char *error, size_t error_size);
const struct nd_input_rule *
nd_input_rule_match(const struct nd_input_rules *rules,
                    const uint8_t receiver[NDC_UUID_SIZE],
                    const uint8_t device[NDC_UUID_SIZE]);
void nd_input_rules_free(struct nd_input_rules *rules);

struct nd_input_mirror_device {
  int used, fd;
  uint16_t handle;
  uint8_t uuid[NDC_UUID_SIZE];
  char name[NDC_INPUT_NAME_MAX];
  const struct nd_input_rule *rule;
};
/* Sends one message to the receiver; nonzero on failure. */
typedef int (*nd_input_mirror_send)(void *opaque, uint16_t type,
                                    const void *payload, uint32_t len);
struct nd_input_mirror {
  const struct nd_input_rules *rules;
  char peer[64];
  unsigned serial;
  int have_receiver;
  uint8_t receiver[NDC_UUID_SIZE];
  struct nd_input_mirror_device devices[NDC_INPUT_MAX_DEVICES];
  /* The device being announced, while its axes arrive. */
  int pending;
  struct ndc_input_device announce;
  struct ndc_input_axis axes[NDC_INPUT_MAX_AXES];
  unsigned axes_received;
  nd_input_mirror_send send;
  void *opaque;
};
void nd_input_mirror_init(struct nd_input_mirror *mirror,
                          const struct nd_input_rules *rules, const char *peer,
                          unsigned serial, nd_input_mirror_send send,
                          void *opaque);
/* Handles one NDC_INPUT_* message from the receiver. -1 means the receiver
 * broke the protocol or the reply could not be sent. */
int nd_input_mirror_message(struct nd_input_mirror *mirror, uint16_t type,
                            const void *payload, uint32_t len);
/* Mirrors that can receive LED or force-feedback output from applications. */
unsigned nd_input_mirror_pollfds(const struct nd_input_mirror *mirror,
                                 struct pollfd *fds, unsigned capacity);
/* Forwards the output waiting on one of those descriptors. */
int nd_input_mirror_output(struct nd_input_mirror *mirror, int fd);
void nd_input_mirror_clear(struct nd_input_mirror *mirror);
#endif
