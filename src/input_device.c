// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "input_device.h"
#include "input_names.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <sodium.h>
#include <stdio.h>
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

void nd_uuid_format(char text[ND_UUID_TEXT], const uint8_t uuid[NDC_UUID_SIZE]) {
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
