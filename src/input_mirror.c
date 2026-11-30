// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "input_mirror.h"
#include "input_device.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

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

static int dropped(const struct nd_input_rule *rule, uint16_t type,
                   uint16_t code) {
  if (!rule)
    return 0;
  if (type < 32 && (rule->drop_types >> type & 1))
    return 1;
  unsigned bits = 0;
  const uint8_t *map = drop_map((struct nd_input_rule *)rule, type, &bits);
  return map && code < bits && nd_bit_test(map, code);
}

void nd_input_mirror_init(struct nd_input_mirror *mirror,
                          const struct nd_input_rules *rules, const char *peer,
                          unsigned serial, nd_input_mirror_send send,
                          void *opaque) {
  memset(mirror, 0, sizeof(*mirror));
  mirror->rules = rules;
  snprintf(mirror->peer, sizeof(mirror->peer), "%s", peer);
  mirror->serial = serial;
  mirror->pending = -1;
  mirror->send = send;
  mirror->opaque = opaque;
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    mirror->devices[i].fd = -1;
}

static struct nd_input_mirror_device *find(struct nd_input_mirror *mirror,
                                           uint16_t handle) {
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    if (mirror->devices[i].used && mirror->devices[i].handle == handle)
      return &mirror->devices[i];
  return NULL;
}

static void destroy(struct nd_input_mirror_device *device) {
  if (device->fd >= 0) {
    (void)ioctl(device->fd, UI_DEV_DESTROY);
    close(device->fd);
  }
  memset(device, 0, sizeof(*device));
  device->fd = -1;
}

struct capability {
  uint16_t type;
  const uint8_t *bits;
  unsigned count;
  unsigned long request;
};

/* Recreates the receiver's device without what its rule drops. Returns the
 * uinput descriptor, or -1 with errno ENODATA when nothing is left. */
static int create_mirror(const struct nd_input_mirror *mirror,
                         const struct ndc_input_device *d,
                         const struct ndc_input_axis *axes, unsigned axis_count,
                         const struct nd_input_rule *rule, uint16_t handle) {
  int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return -1;
  uint16_t effects = ntohs(d->ff_effects);
  if (effects > FF_MAX_EFFECTS)
    effects = FF_MAX_EFFECTS;
  const struct capability caps[] = {
      {EV_KEY, d->key, KEY_CNT < NDC_INPUT_KEY_BITS ? KEY_CNT : NDC_INPUT_KEY_BITS,
       UI_SET_KEYBIT},
      {EV_REL, d->rel, REL_CNT < NDC_INPUT_REL_BITS ? REL_CNT : NDC_INPUT_REL_BITS,
       UI_SET_RELBIT},
      {EV_MSC, d->msc, MSC_CNT < NDC_INPUT_MSC_BITS ? MSC_CNT : NDC_INPUT_MSC_BITS,
       UI_SET_MSCBIT},
      {EV_SW, d->sw, SW_CNT < NDC_INPUT_SW_BITS ? SW_CNT : NDC_INPUT_SW_BITS,
       UI_SET_SWBIT},
      {EV_LED, d->led, LED_CNT < NDC_INPUT_LED_BITS ? LED_CNT : NDC_INPUT_LED_BITS,
       UI_SET_LEDBIT},
      {EV_FF, d->ff, effects ? (FF_CNT < NDC_INPUT_FF_BITS ? FF_CNT : NDC_INPUT_FF_BITS) : 0,
       UI_SET_FFBIT},
  };
  /* Miscellaneous events alone do not make a useful device. */
  unsigned useful = 0, keys = 0;
  for (unsigned c = 0; c < sizeof(caps) / sizeof(caps[0]); c++) {
    if (!nd_bit_test(d->ev, caps[c].type) || dropped(rule, caps[c].type, 0xffff))
      continue;
    int typed = 0;
    for (unsigned code = 0; code < caps[c].count; code++) {
      if (!nd_bit_test(caps[c].bits, code) || dropped(rule, caps[c].type, (uint16_t)code))
        continue;
      if ((!typed && ioctl(fd, UI_SET_EVBIT, caps[c].type) < 0) ||
          ioctl(fd, caps[c].request, code) < 0)
        goto fail;
      typed = 1;
      useful += caps[c].type != EV_MSC;
      keys += caps[c].type == EV_KEY;
    }
  }
  if (nd_bit_test(d->ev, EV_ABS) && !dropped(rule, EV_ABS, 0xffff)) {
    int typed = 0;
    for (unsigned i = 0; i < axis_count; i++) {
      uint16_t code = ntohs(axes[i].code);
      if (dropped(rule, EV_ABS, code))
        continue;
      struct uinput_abs_setup setup = {
          .code = code,
          .absinfo = {.value = (int32_t)ntohl((uint32_t)axes[i].value),
                      .minimum = (int32_t)ntohl((uint32_t)axes[i].minimum),
                      .maximum = (int32_t)ntohl((uint32_t)axes[i].maximum),
                      .fuzz = (int32_t)ntohl((uint32_t)axes[i].fuzz),
                      .flat = (int32_t)ntohl((uint32_t)axes[i].flat),
                      .resolution = (int32_t)ntohl((uint32_t)axes[i].resolution)}};
      if ((!typed && ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0) ||
          ioctl(fd, UI_SET_ABSBIT, code) < 0 || ioctl(fd, UI_ABS_SETUP, &setup) < 0)
        goto fail;
      typed = 1;
      useful++;
    }
  }
  if (!useful) {
    close(fd);
    errno = ENODATA;
    return -1;
  }
  if (keys && nd_bit_test(d->ev, EV_REP) && ioctl(fd, UI_SET_EVBIT, EV_REP) < 0)
    goto fail;
  for (unsigned prop = 0; prop < INPUT_PROP_CNT && prop < NDC_INPUT_PROP_BITS; prop++)
    if (nd_bit_test(d->props, prop) && ioctl(fd, UI_SET_PROPBIT, prop) < 0)
      goto fail;
  /* The receiver recognises its own mirrors by this prefix and skips them. */
  char phys[64];
  snprintf(phys, sizeof(phys), "netdisplay-input/%u/%u", mirror->serial,
           (unsigned)handle);
  struct uinput_setup setup;
  memset(&setup, 0, sizeof(setup));
  setup.id.bustype = ntohs(d->bustype);
  setup.id.vendor = ntohs(d->vendor);
  setup.id.product = ntohs(d->product);
  setup.id.version = ntohs(d->version);
  snprintf(setup.name, sizeof(setup.name), "%s", d->name);
  setup.ff_effects_max = effects;
  if (ioctl(fd, UI_SET_PHYS, phys) < 0 || ioctl(fd, UI_DEV_SETUP, &setup) < 0 ||
      ioctl(fd, UI_DEV_CREATE) < 0)
    goto fail;
  /* Applications see the receiver's switch positions from the start. */
  struct input_event initial[NDC_INPUT_SW_BITS + 1];
  unsigned n = 0;
  if (nd_bit_test(d->ev, EV_SW))
    for (unsigned code = 0; code < SW_CNT && code < NDC_INPUT_SW_BITS; code++)
      if (nd_bit_test(d->sw, code) && nd_bit_test(d->sw_state, code) &&
          !dropped(rule, EV_SW, (uint16_t)code))
        initial[n++] = (struct input_event){.type = EV_SW, .code = (uint16_t)code, .value = 1};
  if (n) {
    initial[n++] = (struct input_event){.type = EV_SYN, .code = SYN_REPORT};
    (void)!write(fd, initial, n * sizeof(initial[0]));
  }
  return fd;
fail:;
  int error = errno;
  close(fd);
  errno = error;
  return -1;
}

static int send_status(struct nd_input_mirror *mirror, uint16_t handle,
                       uint16_t flags) {
  struct ndc_input_status status = {.handle = htons(handle),
                                    .flags = htons(flags)};
  return mirror->send(mirror->opaque, NDC_INPUT_STATUS, &status,
                      sizeof(status)) ? -1 : 0;
}

static int finish_device(struct nd_input_mirror *mirror) {
  struct ndc_input_device *d = &mirror->announce;
  struct nd_input_mirror_device *slot = &mirror->devices[mirror->pending];
  mirror->pending = -1;
  slot->used = 1;
  slot->fd = -1;
  slot->handle = ntohs(d->handle);
  memcpy(slot->uuid, d->uuid, NDC_UUID_SIZE);
  snprintf(slot->name, sizeof(slot->name), "%s", d->name);
  slot->rule = nd_input_rule_match(mirror->rules, mirror->receiver, d->uuid);
  const struct nd_input_rule *rule = slot->rule;

  char receiver[ND_UUID_TEXT], device[ND_UUID_TEXT], verdict[160];
  nd_uuid_format(receiver, mirror->receiver);
  nd_uuid_format(device, d->uuid);
  uint16_t flags = 0;
  if (rule && rule->deny) {
    snprintf(verdict, sizeof(verdict), "denied by rule %s", rule->match);
  } else {
    slot->fd = create_mirror(mirror, d, mirror->axes, mirror->axes_received,
                             rule, slot->handle);
    if (slot->fd >= 0) {
      flags = NDC_INPUT_ACCEPTED | (rule && rule->no_grab ? NDC_INPUT_NO_GRAB : 0);
      snprintf(verdict, sizeof(verdict), "mirrored%s%s%s",
               rule ? " by rule " : "", rule ? rule->match : "",
               rule && rule->no_grab ? ", not grabbed" : "");
    } else if (errno == ENODATA) {
      snprintf(verdict, sizeof(verdict), "nothing left after rule %s",
               rule ? rule->match : "*");
    } else {
      snprintf(verdict, sizeof(verdict), "cannot mirror: %s", strerror(errno));
    }
  }
  fprintf(stderr,
          "receiver %s input_device=%s/%s \"%s\" (bus %04x vendor %04x "
          "product %04x): %s\n",
          mirror->peer, receiver, device, slot->name, ntohs(d->bustype),
          ntohs(d->vendor), ntohs(d->product), verdict);
  return send_status(mirror, slot->handle, flags);
}

static int start_device(struct nd_input_mirror *mirror, const void *payload) {
  struct ndc_input_device *d = &mirror->announce;
  memcpy(d, payload, sizeof(*d));
  d->name[NDC_INPUT_NAME_MAX - 1] = 0;
  for (char *c = d->name; *c; c++)
    if ((unsigned char)*c < 0x20 || *c == 0x7f || *c == '"')
      *c = '?';
  uint16_t handle = ntohs(d->handle);
  if (!mirror->have_receiver || !handle || find(mirror, handle))
    return -1;
  unsigned axes = 0;
  for (unsigned code = 0; code < NDC_INPUT_ABS_BITS; code++)
    axes += nd_bit_test(d->abs, code);
  if (d->axis_count != (nd_bit_test(d->ev, EV_ABS) ? axes : 0))
    return -1;
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    if (!mirror->devices[i].used) {
      mirror->pending = (int)i;
      break;
    }
  if (mirror->pending < 0)
    return -1;
  mirror->axes_received = 0;
  return d->axis_count ? 0 : finish_device(mirror);
}

static int add_axis(struct nd_input_mirror *mirror, const void *payload) {
  struct ndc_input_axis axis;
  memcpy(&axis, payload, sizeof(axis));
  uint16_t code = ntohs(axis.code);
  if (mirror->pending < 0 || axis.handle != mirror->announce.handle ||
      code >= NDC_INPUT_ABS_BITS || !nd_bit_test(mirror->announce.abs, code))
    return -1;
  for (unsigned i = 0; i < mirror->axes_received; i++)
    if (mirror->axes[i].code == axis.code)
      return -1;
  mirror->axes[mirror->axes_received++] = axis;
  return mirror->axes_received < mirror->announce.axis_count
             ? 0
             : finish_device(mirror);
}

static int inject(struct nd_input_mirror *mirror, const uint8_t *payload,
                  uint32_t len) {
  if (len < 4)
    return -1;
  uint16_t handle = (uint16_t)(payload[0] << 8 | payload[1]);
  unsigned count = (unsigned)(payload[2] << 8 | payload[3]);
  if (!count || count > NDC_INPUT_MAX_EVENTS ||
      len != 4 + count * sizeof(struct ndc_input_event))
    return -1;
  struct nd_input_mirror_device *device = find(mirror, handle);
  if (!device)
    return -1;
  /* Events can be in flight before the receiver learns of a denial. */
  if (device->fd < 0)
    return 0;
  struct input_event events[NDC_INPUT_MAX_EVENTS];
  unsigned n = 0;
  for (unsigned i = 0; i < count; i++) {
    struct ndc_input_event e;
    memcpy(&e, payload + 4 + i * sizeof(e), sizeof(e));
    uint16_t type = ntohs(e.type), code = ntohs(e.code);
    if ((type != EV_SYN && type != EV_KEY && type != EV_REL && type != EV_ABS &&
         type != EV_MSC && type != EV_SW) ||
        dropped(device->rule, type, code))
      continue;
    events[n++] = (struct input_event){
        .type = type, .code = code, .value = (int32_t)ntohl((uint32_t)e.value)};
  }
  if (n) {
    ssize_t written;
    do {
      written = write(device->fd, events, n * sizeof(events[0]));
    } while (written < 0 && errno == EINTR);
  }
  return 0;
}

int nd_input_mirror_message(struct nd_input_mirror *mirror, uint16_t type,
                            const void *payload, uint32_t len) {
  /* An announcement's axes come before anything else. */
  if (mirror->pending >= 0 && type != NDC_INPUT_AXIS)
    return -1;
  switch (type) {
  case NDC_INPUT_RECEIVER: {
    if (len != sizeof(struct ndc_input_receiver) || mirror->have_receiver)
      return -1;
    memcpy(mirror->receiver, payload, NDC_UUID_SIZE);
    mirror->have_receiver = 1;
    char text[ND_UUID_TEXT];
    nd_uuid_format(text, mirror->receiver);
    fprintf(stderr, "receiver %s id %s\n", mirror->peer, text);
    return 0;
  }
  case NDC_INPUT_DEVICE:
    return len == sizeof(struct ndc_input_device) ? start_device(mirror, payload)
                                                  : -1;
  case NDC_INPUT_AXIS:
    return len == sizeof(struct ndc_input_axis) ? add_axis(mirror, payload) : -1;
  case NDC_INPUT_REMOVE: {
    struct ndc_input_remove remove;
    if (len != sizeof(remove))
      return -1;
    memcpy(&remove, payload, sizeof(remove));
    struct nd_input_mirror_device *device = find(mirror, ntohs(remove.handle));
    if (!device)
      return -1;
    destroy(device);
    return 0;
  }
  case NDC_INPUT_EVENTS:
    return inject(mirror, payload, len);
  default:
    return -1;
  }
}

unsigned nd_input_mirror_pollfds(const struct nd_input_mirror *mirror,
                                 struct pollfd *fds, unsigned capacity) {
  unsigned n = 0;
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES && n < capacity; i++)
    if (mirror->devices[i].used && mirror->devices[i].fd >= 0)
      fds[n++] = (struct pollfd){.fd = mirror->devices[i].fd, .events = POLLIN};
  return n;
}

int nd_input_mirror_output(struct nd_input_mirror *mirror, int fd) {
  struct nd_input_mirror_device *device = NULL;
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    if (mirror->devices[i].used && mirror->devices[i].fd == fd)
      device = &mirror->devices[i];
  if (!device)
    return 0;
  int failed = 0;
  struct input_event ev;
  for (int i = 0; i < 64 && read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev);
       i++) {
    if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
      struct uinput_ff_upload upload;
      memset(&upload, 0, sizeof(upload));
      upload.request_id = (uint32_t)ev.value;
      if (ioctl(fd, UI_BEGIN_FF_UPLOAD, &upload) < 0)
        continue;
      struct ndc_input_effect wire;
      struct ff_effect check;
      nd_input_effect_encode(&wire, device->handle, &upload.effect);
      upload.retval = 0;
      if (nd_input_effect_decode(&check, &wire) < 0)
        upload.retval = -EINVAL;
      else if (mirror->send(mirror->opaque, NDC_INPUT_EFFECT, &wire, sizeof(wire)))
        failed = 1;
      (void)ioctl(fd, UI_END_FF_UPLOAD, &upload);
    } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
      struct uinput_ff_erase erase = {.request_id = (uint32_t)ev.value};
      if (ioctl(fd, UI_BEGIN_FF_ERASE, &erase) < 0)
        continue;
      struct ndc_input_effect wire;
      memset(&wire, 0, sizeof(wire));
      wire.handle = htons(device->handle);
      wire.id = (int16_t)htons((uint16_t)erase.effect_id);
      if (mirror->send(mirror->opaque, NDC_INPUT_EFFECT, &wire, sizeof(wire)))
        failed = 1;
      erase.retval = 0;
      (void)ioctl(fd, UI_END_FF_ERASE, &erase);
    } else if (ev.type == EV_LED || ev.type == EV_FF) {
      struct ndc_input_output output = {
          .handle = htons(device->handle),
          .event = {.type = htons(ev.type),
                    .code = htons(ev.code),
                    .value = (int32_t)htonl((uint32_t)ev.value)}};
      if (mirror->send(mirror->opaque, NDC_INPUT_OUTPUT, &output, sizeof(output)))
        failed = 1;
    }
  }
  return failed ? -1 : 0;
}

void nd_input_mirror_clear(struct nd_input_mirror *mirror) {
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    if (mirror->devices[i].used)
      destroy(&mirror->devices[i]);
  mirror->pending = -1;
}
