// SPDX-License-Identifier: GPL-2.0-only
#ifndef NETDISPLAY_INPUT_DEVICE_H
#define NETDISPLAY_INPUT_DEVICE_H
/* Helpers shared by the receiver and the source for per-device input
 * (NDC_FLAG_INPUT_DEVICES). */
#include "control_proto.h"
#include <linux/input.h>
#include <stddef.h>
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

/* input_device=[<receiver>/]<device> allow|deny [drop=NAME,...] [grab=0|1]
 * Both ends read these: the receiver for what it sends, the source for what
 * it mirrors. Either id may be *. The most specific rule wins (device id over
 * receiver id), and the last one among equals. Devices no rule matches are
 * allowed whole. */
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
/* Whether the rule drops this event; code 0xffff asks about the whole type.
 * A NULL rule drops nothing. */
int nd_input_rule_drops(const struct nd_input_rule *rule, uint16_t type,
                        uint16_t code);
/* Whether an announcement has any keys, axes or switches to send. */
int nd_input_device_useful(const struct ndc_input_device *device);
/* Removes what the rule drops from an announcement, so the other end never
 * learns of it, and recounts its axes. Returns nd_input_device_useful(). */
int nd_input_device_strip(struct ndc_input_device *device,
                          const struct nd_input_rule *rule);
#endif
