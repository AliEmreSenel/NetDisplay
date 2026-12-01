// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_INPUT_MIRROR_H
#define NETDISPLAY_INPUT_MIRROR_H
/* Source side of per-device input: server.conf rules decide what each
 * receiver device may do, and accepted devices are recreated through uinput
 * with their own capabilities and ids. */
#include "control_proto.h"
#include "input_device.h"
#include <poll.h>
#include <stddef.h>
#include <stdint.h>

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
