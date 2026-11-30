// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_INPUT_DEVICE_H
#define NETDISPLAY_INPUT_DEVICE_H
/* Helpers shared by the receiver and the source for per-device input
 * (NDC_FLAG_INPUT_DEVICES). */
#include "control_proto.h"
#include <linux/input.h>
#include <stdint.h>

#define ND_UUID_TEXT 37u

static inline int nd_bit_test(const uint8_t *bits, unsigned n) {
  return bits[n / 8] >> (n % 8) & 1;
}
static inline void nd_bit_set(uint8_t *bits, unsigned n) {
  bits[n / 8] |= (uint8_t)(1u << (n % 8));
}
static inline void nd_bit_clear(uint8_t *bits, unsigned n) {
  bits[n / 8] &= (uint8_t)~(1u << (n % 8));
}

/* The same hardware gets the same id on any port and any receiver; two
 * identical devices without a serial number share one. */
void nd_input_device_uuid(uint8_t uuid[NDC_UUID_SIZE], uint16_t bustype,
                          uint16_t vendor, uint16_t product, uint16_t version,
                          const char *name, const char *uniq);
/* Derived from the machine id, so it survives reinstalls of NetDisplay but
 * does not reveal the machine id itself. */
int nd_input_receiver_uuid(uint8_t uuid[NDC_UUID_SIZE]);
void nd_uuid_format(char text[ND_UUID_TEXT], const uint8_t uuid[NDC_UUID_SIZE]);
int nd_uuid_parse(uint8_t uuid[NDC_UUID_SIZE], const char *text);

void nd_input_effect_encode(struct ndc_input_effect *wire, uint16_t handle,
                            const struct ff_effect *effect);
/* Fails for effect types and custom waveforms the wire cannot carry. */
int nd_input_effect_decode(struct ff_effect *effect,
                           const struct ndc_input_effect *wire);

/* Evdev names such as KEY_SLEEP or SW_LID, or EV_SW for a whole type, in
 * which case code is 0xffff. */
int nd_input_name_lookup(const char *name, uint16_t *type, uint16_t *code);
#endif
