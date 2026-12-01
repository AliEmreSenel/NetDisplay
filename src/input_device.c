// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "input_device.h"
#include "input_names.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* RFC 9562 version 8: 122 bits of our hash plus version and variant. */
static void hash_uuid(uint8_t uuid[NDC_UUID_SIZE], const void *data,
                      size_t size) {
  crypto_generichash(uuid, NDC_UUID_SIZE, data, size, NULL, 0);
  uuid[6] = (uint8_t)((uuid[6] & 0x0f) | 0x80);
  uuid[8] = (uint8_t)((uuid[8] & 0x3f) | 0x80);
}

void nd_input_device_uuid(uint8_t uuid[NDC_UUID_SIZE], uint16_t bustype,
                          uint16_t vendor, uint16_t product, uint16_t version,
                          const char *name, const char *uniq) {
  static const char domain[] = "netdisplay input device v1";
  uint8_t data[sizeof(domain) + 8 + NDC_INPUT_NAME_MAX + 1 + 128 + 1];
  size_t n = 0;
  memcpy(data, domain, sizeof(domain));
  n += sizeof(domain);
  const uint16_t ids[] = {bustype, vendor, product, version};
  for (unsigned i = 0; i < 4; i++) {
    data[n++] = (uint8_t)(ids[i] >> 8);
    data[n++] = (uint8_t)ids[i];
  }
  size_t name_len = strnlen(name, NDC_INPUT_NAME_MAX);
  memcpy(data + n, name, name_len);
  n += name_len;
  data[n++] = 0;
  size_t uniq_len = strnlen(uniq, 128);
  memcpy(data + n, uniq, uniq_len);
  n += uniq_len;
  data[n++] = 0;
  hash_uuid(uuid, data, n);
}

int nd_input_receiver_uuid(uint8_t uuid[NDC_UUID_SIZE]) {
  static const char *const paths[] = {"/etc/machine-id",
                                      "/var/lib/dbus/machine-id"};
  static const char domain[] = "netdisplay receiver v1";
  for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
    int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      continue;
    uint8_t data[sizeof(domain) + 32];
    memcpy(data, domain, sizeof(domain));
    ssize_t got = read(fd, data + sizeof(domain), 32);
    close(fd);
    int valid = got == 32;
    for (unsigned j = 0; valid && j < 32; j++)
      valid = !!strchr("0123456789abcdef", data[sizeof(domain) + j]) &&
              data[sizeof(domain) + j];
    if (valid) {
      hash_uuid(uuid, data, sizeof(data));
      return 0;
    }
  }
  errno = ENOENT;
  return -1;
}

void nd_uuid_format(char text[ND_UUID_TEXT],
                    const uint8_t uuid[NDC_UUID_SIZE]) {
  static const char hex[] = "0123456789abcdef";
  size_t n = 0;
  for (unsigned i = 0; i < NDC_UUID_SIZE; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      text[n++] = '-';
    text[n++] = hex[uuid[i] >> 4];
    text[n++] = hex[uuid[i] & 15];
  }
  text[n] = 0;
}

int nd_uuid_parse(uint8_t uuid[NDC_UUID_SIZE], const char *text) {
  if (strlen(text) != ND_UUID_TEXT - 1)
    return -1;
  for (unsigned i = 0, n = 0; i < NDC_UUID_SIZE; i++) {
    if (i == 4 || i == 6 || i == 8 || i == 10) {
      if (text[n++] != '-')
        return -1;
    }
    int value = 0;
    for (int half = 0; half < 2; half++) {
      char c = text[n++];
      int digit = c >= '0' && c <= '9'   ? c - '0'
                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                         : -1;
      if (digit < 0)
        return -1;
      value = value << 4 | digit;
    }
    uuid[i] = (uint8_t)value;
  }
  return 0;
}

/* Every effect the wire carries is a run of 16-bit fields at the start of
 * the union; periodic effects also have a custom waveform pointer after
 * them, which never crosses the wire. */
#define EFFECT_WORDS 12u
_Static_assert(sizeof(((struct ff_effect *)0)->u) >= EFFECT_WORDS * 2,
               "ff_effect union shrank");

static int effect_type_known(uint16_t type) {
  switch (type) {
  case FF_RUMBLE:
  case FF_PERIODIC:
  case FF_CONSTANT:
  case FF_SPRING:
  case FF_FRICTION:
  case FF_DAMPER:
  case FF_INERTIA:
  case FF_RAMP:
    return 1;
  default:
    return 0;
  }
}

void nd_input_effect_encode(struct ndc_input_effect *wire, uint16_t handle,
                            const struct ff_effect *effect) {
  memset(wire, 0, sizeof(*wire));
  wire->handle = htons(handle);
  wire->id = (int16_t)htons((uint16_t)effect->id);
  wire->type = htons(effect->type);
  wire->direction = htons(effect->direction);
  wire->trigger_button = htons(effect->trigger.button);
  wire->trigger_interval = htons(effect->trigger.interval);
  wire->replay_length = htons(effect->replay.length);
  wire->replay_delay = htons(effect->replay.delay);
  uint16_t words[EFFECT_WORDS];
  memcpy(words, &effect->u, sizeof(words));
  /* A periodic effect's nine fields are followed by its custom waveform. */
  unsigned used = effect->type == FF_PERIODIC ? 9 : EFFECT_WORDS;
  for (unsigned i = 0; i < used; i++)
    wire->params[i] = htons(words[i]);
}

int nd_input_effect_decode(struct ff_effect *effect,
                           const struct ndc_input_effect *wire) {
  memset(effect, 0, sizeof(*effect));
  effect->type = ntohs(wire->type);
  if (!effect_type_known(effect->type))
    return -1;
  effect->id = (int16_t)ntohs((uint16_t)wire->id);
  effect->direction = ntohs(wire->direction);
  effect->trigger.button = ntohs(wire->trigger_button);
  effect->trigger.interval = ntohs(wire->trigger_interval);
  effect->replay.length = ntohs(wire->replay_length);
  effect->replay.delay = ntohs(wire->replay_delay);
  uint16_t words[EFFECT_WORDS];
  for (unsigned i = 0; i < EFFECT_WORDS; i++)
    words[i] = ntohs(wire->params[i]);
  memcpy(&effect->u, words, sizeof(words));
  if (effect->type == FF_PERIODIC) {
    if (effect->u.periodic.waveform == FF_CUSTOM)
      return -1;
    effect->u.periodic.custom_len = 0;
    effect->u.periodic.custom_data = NULL;
  }
  return 0;
}

int nd_input_name_lookup(const char *name, uint16_t *type, uint16_t *code) {
  for (size_t i = 0; i < sizeof(nd_input_names) / sizeof(nd_input_names[0]);
       i++) {
    if (!strcmp(nd_input_names[i].name, name)) {
      *type = nd_input_names[i].type;
      *code = nd_input_names[i].code;
      return 0;
    }
  }
  return -1;
}

static int parse_id(const char *text, uint8_t uuid[NDC_UUID_SIZE],
                    unsigned char *any) {
  *any = !strcmp(text, "*");
  return *any ? 0 : nd_uuid_parse(uuid, text);
}

static uint8_t *drop_map(struct nd_input_rule *rule, uint16_t type,
                         unsigned *bits) {
  switch (type) {
  case EV_KEY:
    *bits = NDC_INPUT_KEY_BITS;
    return rule->drop_key;
  case EV_REL:
    *bits = NDC_INPUT_REL_BITS;
    return rule->drop_rel;
  case EV_ABS:
    *bits = NDC_INPUT_ABS_BITS;
    return rule->drop_abs;
  case EV_MSC:
    *bits = NDC_INPUT_MSC_BITS;
    return rule->drop_msc;
  case EV_SW:
    *bits = NDC_INPUT_SW_BITS;
    return rule->drop_sw;
  case EV_LED:
    *bits = NDC_INPUT_LED_BITS;
    return rule->drop_led;
  default:
    return NULL;
  }
}

static int parse_drops(struct nd_input_rule *rule, char *list, char *error,
                       size_t error_size) {
  char *save = NULL;
  for (char *name = strtok_r(list, ",", &save); name;
       name = strtok_r(NULL, ",", &save)) {
    uint16_t type, code;
    unsigned bits = 0;
    if (nd_input_name_lookup(name, &type, &code) < 0) {
      snprintf(error, error_size, "unknown input event name %s", name);
      return -1;
    }
    if (code == 0xffff && type != EV_SYN && type < 32) {
      rule->drop_types |= 1u << type;
      continue;
    }
    uint8_t *map = drop_map(rule, type, &bits);
    if (!map || code == 0xffff || code >= bits) {
      snprintf(error, error_size, "cannot drop %s", name);
      return -1;
    }
    nd_bit_set(map, code);
  }
  return 0;
}

int nd_input_rule_parse(struct nd_input_rules *rules, const char *value,
                        char *error, size_t error_size) {
  char copy[1024];
  if (strlen(value) >= sizeof(copy)) {
    snprintf(error, error_size, "input_device rule too long");
    return -1;
  }
  snprintf(copy, sizeof(copy), "%s", value);
  struct nd_input_rule rule;
  memset(&rule, 0, sizeof(rule));
  char *save = NULL;
  char *match = strtok_r(copy, " \t", &save);
  char *action = match ? strtok_r(NULL, " \t", &save) : NULL;
  if (!match || !action || strlen(match) >= sizeof(rule.match)) {
    snprintf(error, error_size,
             "input_device needs [<receiver>/]<device> allow|deny");
    return -1;
  }
  snprintf(rule.match, sizeof(rule.match), "%s", match);
  char *slash = strchr(match, '/');
  if (slash)
    *slash = 0;
  if (parse_id(slash ? match : "*", rule.receiver, &rule.any_receiver) < 0 ||
      parse_id(slash ? slash + 1 : match, rule.device, &rule.any_device) < 0) {
    snprintf(error, error_size, "input_device id %s is not * or a UUID",
             rule.match);
    return -1;
  }
  if (!strcmp(action, "deny"))
    rule.deny = 1;
  else if (strcmp(action, "allow")) {
    snprintf(error, error_size, "input_device action must be allow or deny");
    return -1;
  }
  for (char *option = strtok_r(NULL, " \t", &save); option;
       option = strtok_r(NULL, " \t", &save)) {
    if (!strncmp(option, "drop=", 5)) {
      if (parse_drops(&rule, option + 5, error, error_size) < 0)
        return -1;
    } else if (!strcmp(option, "grab=0") || !strcmp(option, "grab=1")) {
      rule.no_grab = option[5] == '0';
    } else {
      snprintf(error, error_size, "unknown input_device option %s", option);
      return -1;
    }
  }
  struct nd_input_rule *grown =
      realloc(rules->rules, (rules->count + 1) * sizeof(*grown));
  if (!grown) {
    snprintf(error, error_size, "out of memory");
    return -1;
  }
  rules->rules = grown;
  rules->rules[rules->count++] = rule;
  return 0;
}

const struct nd_input_rule *
nd_input_rule_match(const struct nd_input_rules *rules,
                    const uint8_t receiver[NDC_UUID_SIZE],
                    const uint8_t device[NDC_UUID_SIZE]) {
  const struct nd_input_rule *best = NULL;
  int best_score = -1;
  for (size_t i = 0; i < rules->count; i++) {
    const struct nd_input_rule *r = &rules->rules[i];
    if ((!r->any_receiver && memcmp(r->receiver, receiver, NDC_UUID_SIZE)) ||
        (!r->any_device && memcmp(r->device, device, NDC_UUID_SIZE)))
      continue;
    int score = (!r->any_device) * 2 + !r->any_receiver;
    if (score >= best_score) {
      best = r;
      best_score = score;
    }
  }
  return best;
}

void nd_input_rules_free(struct nd_input_rules *rules) {
  free(rules->rules);
  rules->rules = NULL;
  rules->count = 0;
}

int nd_input_rule_drops(const struct nd_input_rule *rule, uint16_t type,
                        uint16_t code) {
  if (!rule)
    return 0;
  if (type < 32 && (rule->drop_types >> type & 1))
    return 1;
  unsigned bits = 0;
  const uint8_t *map = drop_map((struct nd_input_rule *)rule, type, &bits);
  return map && code < bits && nd_bit_test(map, code);
}

int nd_input_device_useful(const struct ndc_input_device *d) {
  const struct {
    uint16_t type;
    const uint8_t *bits;
    unsigned size;
  } inputs[] = {{EV_KEY, d->key, sizeof(d->key)},
                {EV_REL, d->rel, sizeof(d->rel)},
                {EV_ABS, d->abs, sizeof(d->abs)},
                {EV_SW, d->sw, sizeof(d->sw)}};
  for (unsigned i = 0; i < sizeof(inputs) / sizeof(inputs[0]); i++) {
    if (!nd_bit_test(d->ev, inputs[i].type))
      continue;
    for (unsigned b = 0; b < inputs[i].size; b++)
      if (inputs[i].bits[b])
        return 1;
  }
  return 0;
}

int nd_input_device_strip(struct ndc_input_device *d,
                          const struct nd_input_rule *rule) {
  struct {
    uint16_t type;
    uint8_t *bits;
    unsigned size;
  } maps[] = {
      {EV_KEY, d->key, sizeof(d->key)}, {EV_REL, d->rel, sizeof(d->rel)},
      {EV_ABS, d->abs, sizeof(d->abs)}, {EV_MSC, d->msc, sizeof(d->msc)},
      {EV_SW, d->sw, sizeof(d->sw)},    {EV_LED, d->led, sizeof(d->led)},
      {EV_FF, d->ff, sizeof(d->ff)}};
  for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
    int any = 0;
    for (unsigned code = 0; code < maps[i].size * 8; code++) {
      if (!nd_bit_test(d->ev, maps[i].type) ||
          nd_input_rule_drops(rule, maps[i].type, (uint16_t)code))
        nd_bit_clear(maps[i].bits, code);
      any |= nd_bit_test(maps[i].bits, code);
    }
    if (!any)
      nd_bit_clear(d->ev, maps[i].type);
  }
  for (unsigned type = 1; type < NDC_INPUT_EV_BITS; type++)
    if (nd_input_rule_drops(rule, (uint16_t)type, 0xffff))
      nd_bit_clear(d->ev, type);
  if (!nd_bit_test(d->ev, EV_FF))
    d->ff_effects = 0;
  /* Repeat without keys, or switch positions without switches, mean nothing. */
  if (!nd_bit_test(d->ev, EV_KEY))
    nd_bit_clear(d->ev, EV_REP);
  for (unsigned b = 0; b < sizeof(d->sw_state); b++)
    d->sw_state[b] &= d->sw[b];
  unsigned axes = 0;
  for (unsigned code = 0; code < NDC_INPUT_ABS_BITS; code++)
    axes += nd_bit_test(d->abs, code);
  d->axis_count = (uint8_t)axes;
  return nd_input_device_useful(d);
}
