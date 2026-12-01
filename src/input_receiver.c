// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "input_receiver.h"
#include "common.h"
#include "input_device.h"
#include "session.h"
#include <glob.h>
#include <poll.h>
#include <sodium.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8u)
#define NBITS(x) (((x) + BITS_PER_LONG - 1u) / BITS_PER_LONG)
#define TEST_BIT(a, b)                                                         \
  (((a)[(b) / BITS_PER_LONG] >> ((b) % BITS_PER_LONG)) & 1ul)
#define MAX_INPUT_DEVS ((int)ND_INPUT_MAX_DEVICES)
/* Multitouch axes after ABS_MT_SLOT, up to ABS_MT_TOOL_Y. */
#define MT_FIRST 0x30u
#define MT_LAST 0x3du
#define MT_MAX_SLOTS 64u

struct nd_input_dev {
  int fd;
  int keyboard, grabbed, grab_warned, dropped;
  dev_t rdev;
  ino_t inode;
  struct nd_input_keys keys;
  /* Class for sources without per-device input; 0 if they never see it. */
  uint8_t cls;
  /* This receiver's own rule. A local device is never read, grabbed or
   * announced. */
  const struct nd_input_rule *rule;
  int local;
  char path[256];
  struct input_absinfo abs_x, abs_y, mt_x, mt_y, pressure, mt_pressure;
  int have_abs_x, have_abs_y, have_mt_x, have_mt_y, have_pressure,
      have_mt_pressure;
  /* Per-device sessions. handle is 0 until announced; status is set once the
   * source has decided. */
  struct ndc_input_device desc;
  uint16_t handle;
  int status, accepted, no_grab;
  uint8_t sw_state[NDC_INPUT_SW_BITS / 8];
  struct ndc_input_events frame;
  unsigned frame_count;
  /* Source effect id -> id on this device, -1 when not uploaded. */
  int16_t effects[FF_MAX_EFFECTS];
};

static int get_bits(int fd, int ev, unsigned long *bits, size_t nbytes) {
  memset(bits, 0, nbytes);
  return ioctl(fd, EVIOCGBIT(ev, nbytes), bits);
}

static uint8_t classify_input(int fd) {
  unsigned long evbits[NBITS(EV_MAX + 1)];
  if (get_bits(fd, 0, evbits, sizeof(evbits)) < 0)
    return 0;

  if (TEST_BIT(evbits, EV_ABS)) {
    unsigned long absbits[NBITS(ABS_MAX + 1)];
    if (get_bits(fd, EV_ABS, absbits, sizeof(absbits)) >= 0 &&
        TEST_BIT(absbits, ABS_MT_POSITION_X) &&
        TEST_BIT(absbits, ABS_MT_POSITION_Y))
      return NDC_DEV_TOUCHPAD;
  }

  if (TEST_BIT(evbits, EV_REL)) {
    unsigned long relbits[NBITS(REL_MAX + 1)];
    if (get_bits(fd, EV_REL, relbits, sizeof(relbits)) >= 0 &&
        TEST_BIT(relbits, REL_X) && TEST_BIT(relbits, REL_Y))
      return NDC_DEV_KBM;
  }

  if (TEST_BIT(evbits, EV_KEY)) {
    unsigned long keybits[NBITS(KEY_MAX + 1)];
    if (get_bits(fd, EV_KEY, keybits, sizeof(keybits)) >= 0 &&
        TEST_BIT(keybits, KEY_A) && TEST_BIT(keybits, KEY_SPACE) &&
        TEST_BIT(keybits, KEY_ENTER))
      return NDC_DEV_KBM;
  }
  return 0;
}

static void read_abs(int fd, int code, struct input_absinfo *a, int *have) {
  if (ioctl(fd, EVIOCGABS(code), a) == 0 && a->maximum > a->minimum)
    *have = 1;
}

static int is_keyboard(int fd) {
  unsigned long bits[NBITS(KEY_CNT)];
  return get_bits(fd, EV_KEY, bits, sizeof(bits)) >= 0 &&
         TEST_BIT(bits, KEY_A) && TEST_BIT(bits, KEY_SPACE) &&
         TEST_BIT(bits, KEY_ENTER);
}

static void wire_bits(uint8_t *out, unsigned out_bits,
                      const unsigned long *bits, unsigned count) {
  for (unsigned n = 0; n < count && n < out_bits; n++)
    if (TEST_BIT(bits, n))
      nd_bit_set(out, n);
}

static void query_bits(int fd, int type, uint8_t *out, unsigned out_bits,
                       unsigned count) {
  unsigned long bits[NBITS(KEY_CNT)];
  if (get_bits(fd, type, bits, sizeof(bits)) >= 0)
    wire_bits(out, out_bits, bits, count);
}

static void read_switches(int fd, uint8_t state[NDC_INPUT_SW_BITS / 8]) {
  unsigned long bits[NBITS(SW_CNT)] = {0};
  memset(state, 0, NDC_INPUT_SW_BITS / 8);
  if (ioctl(fd, EVIOCGSW(sizeof(bits)), bits) >= 0)
    wire_bits(state, NDC_INPUT_SW_BITS, bits, SW_CNT);
}

/* The announcement minus its handle and switch positions, which belong to
 * a session. Returns whether the device has anything to forward. */
static int describe(int fd, struct ndc_input_device *w) {
  memset(w, 0, sizeof(*w));
  struct input_id id = {0};
  char uniq[128] = "";
  (void)ioctl(fd, EVIOCGID, &id);
  (void)ioctl(fd, EVIOCGNAME(sizeof(w->name) - 1), w->name);
  (void)ioctl(fd, EVIOCGUNIQ(sizeof(uniq) - 1), uniq);
  w->bustype = htons(id.bustype);
  w->vendor = htons(id.vendor);
  w->product = htons(id.product);
  w->version = htons(id.version);
  nd_input_device_uuid(w->uuid, id.bustype, id.vendor, id.product, id.version,
                       w->name, uniq);
  unsigned long props[NBITS(INPUT_PROP_CNT)] = {0};
  if (ioctl(fd, EVIOCGPROP(sizeof(props)), props) >= 0)
    wire_bits(w->props, NDC_INPUT_PROP_BITS, props, INPUT_PROP_CNT);
  query_bits(fd, 0, w->ev, NDC_INPUT_EV_BITS, EV_CNT);
  query_bits(fd, EV_KEY, w->key, NDC_INPUT_KEY_BITS, KEY_CNT);
  query_bits(fd, EV_REL, w->rel, NDC_INPUT_REL_BITS, REL_CNT);
  query_bits(fd, EV_ABS, w->abs, NDC_INPUT_ABS_BITS, ABS_CNT);
  query_bits(fd, EV_MSC, w->msc, NDC_INPUT_MSC_BITS, MSC_CNT);
  query_bits(fd, EV_SW, w->sw, NDC_INPUT_SW_BITS, SW_CNT);
  query_bits(fd, EV_LED, w->led, NDC_INPUT_LED_BITS, LED_CNT);
  query_bits(fd, EV_FF, w->ff, NDC_INPUT_FF_BITS, FF_CNT);
  int effects = 0;
  if (nd_bit_test(w->ev, EV_FF) && ioctl(fd, EVIOCGEFFECTS, &effects) == 0 &&
      effects > 0)
    w->ff_effects =
        htons((uint16_t)(effects < FF_MAX_EFFECTS ? effects : FF_MAX_EFFECTS));
  unsigned axes = 0;
  for (unsigned code = 0;
       nd_bit_test(w->ev, EV_ABS) && code < NDC_INPUT_ABS_BITS; code++)
    axes += nd_bit_test(w->abs, code);
  w->axis_count = (uint8_t)axes;
  /* Devices that only beep or light LEDs have nothing to send. */
  return nd_input_device_useful(w);
}

/* Devices NetDisplay itself created, on a machine that is also a source. */
static int own_device(int fd) {
  char phys[64] = "";
  struct input_id id = {0};
  (void)ioctl(fd, EVIOCGPHYS(sizeof(phys) - 1), phys);
  (void)ioctl(fd, EVIOCGID, &id);
  return !strncmp(phys, "netdisplay-input/", 17) ||
         (id.bustype == BUS_VIRTUAL && id.vendor == 0x4e44);
}

static int wants_grab(const struct nd_input_context *ctx,
                      const struct nd_input_dev *d) {
  if (!ctx->grab || ctx->prompting || d->local || (d->rule && d->rule->no_grab))
    return 0;
  /* The source decides per device; until it has, keep the old behaviour so
   * keystrokes never reach the terminal in between. */
  if (ctx->forward && ctx->devices && d->status)
    return d->accepted && !d->no_grab;
  return d->cls != 0;
}

static void set_grab(struct nd_input_dev *d, int grab) {
  if (grab == d->grabbed)
    return;
  if (ioctl(d->fd, EVIOCGRAB, grab) == 0) {
    d->grabbed = grab;
    d->grab_warned = 0;
  } else if (grab && !d->grab_warned) {
    fprintf(stderr, "warning: cannot grab %s: %s\n", d->path, strerror(errno));
    d->grab_warned = 1;
  }
}

/* Caller holds send_mutex; session detachment cannot race fd reuse. */
static int send_msg(struct nd_input_context *ctx, uint16_t type,
                    const void *payload, uint32_t len) {
  if (!ctx->forward || !ctx->channel)
    return 0;
  int r = ndc_send_msg(ctx->channel, type, payload, len);
  if (r < 0) {
    ctx->forward = 0;
    shutdown(ctx->channel->fd, SHUT_RDWR);
  }
  return r;
}

static int send_input(struct nd_input_context *ctx, uint8_t dev, uint16_t type,
                      uint16_t code, int value) {
  struct ndc_input w = {.device = dev,
                        .type = htons(type),
                        .code = htons(code),
                        .value = (int32_t)htonl((uint32_t)value)};
  return send_msg(ctx, NDC_INPUT, &w, sizeof(w));
}

static void announce(struct nd_input_context *ctx, struct nd_input_dev *d) {
  if (!ctx->forward || !ctx->devices || d->handle || d->local)
    return;
  if (!++ctx->next_handle)
    ctx->next_handle = 1;
  d->handle = ctx->next_handle;
  struct ndc_input_device w = d->desc;
  w.handle = htons(d->handle);
  read_switches(d->fd, d->sw_state);
  for (unsigned b = 0; b < sizeof(w.sw_state); b++)
    w.sw_state[b] = d->sw_state[b] & w.sw[b];
  if (send_msg(ctx, NDC_INPUT_DEVICE, &w, sizeof(w)) < 0)
    return;
  for (unsigned code = 0; w.axis_count && code < NDC_INPUT_ABS_BITS; code++) {
    if (!nd_bit_test(w.abs, code))
      continue;
    struct input_absinfo a = {0};
    (void)ioctl(d->fd, EVIOCGABS(code), &a);
    struct ndc_input_axis axis = {
        .handle = w.handle,
        .code = htons((uint16_t)code),
        .value = (int32_t)htonl((uint32_t)a.value),
        .minimum = (int32_t)htonl((uint32_t)a.minimum),
        .maximum = (int32_t)htonl((uint32_t)a.maximum),
        .fuzz = (int32_t)htonl((uint32_t)a.fuzz),
        .flat = (int32_t)htonl((uint32_t)a.flat),
        .resolution = (int32_t)htonl((uint32_t)a.resolution)};
    if (send_msg(ctx, NDC_INPUT_AXIS, &axis, sizeof(axis)) < 0)
      return;
  }
}

static void flush_frame(struct nd_input_context *ctx, struct nd_input_dev *d) {
  if (!d->frame_count)
    return;
  d->frame.handle = htons(d->handle);
  d->frame.count = htons((uint16_t)d->frame_count);
  (void)send_msg(ctx, NDC_INPUT_EVENTS, &d->frame,
                 (uint32_t)(4 + d->frame_count * sizeof(d->frame.events[0])));
  d->frame_count = 0;
}

static void queue_event(struct nd_input_context *ctx, struct nd_input_dev *d,
                        uint16_t type, uint16_t code, int value) {
  if (!d->accepted ||
      (type != EV_SYN && nd_input_rule_drops(d->rule, type, code)))
    return;
  d->frame.events[d->frame_count++] =
      (struct ndc_input_event){.type = htons(type),
                               .code = htons(code),
                               .value = (int32_t)htonl((uint32_t)value)};
  if (d->frame_count == NDC_INPUT_MAX_EVENTS ||
      (type == EV_SYN && code == SYN_REPORT))
    flush_frame(ctx, d);
}

/* After SYN_DROPPED, bring the source's mirror to the device's real state. */
static void resync_device(struct nd_input_context *ctx,
                          struct nd_input_dev *d) {
  unsigned long keys[NBITS(KEY_CNT)] = {0};
  if (ioctl(d->fd, EVIOCGKEY(sizeof(keys)), keys) >= 0)
    for (unsigned key = 0; key < KEY_CNT; key++) {
      int down = (int)TEST_BIT(keys, key);
      if (down != d->keys.down[key]) {
        d->keys.down[key] = (unsigned char)down;
        queue_event(ctx, d, EV_KEY, (uint16_t)key, down);
      }
    }
  if (nd_bit_test(d->desc.ev, EV_SW)) {
    uint8_t now[NDC_INPUT_SW_BITS / 8];
    read_switches(d->fd, now);
    for (unsigned code = 0; code < NDC_INPUT_SW_BITS; code++)
      if (nd_bit_test(d->desc.sw, code) &&
          nd_bit_test(now, code) != nd_bit_test(d->sw_state, code))
        queue_event(ctx, d, EV_SW, (uint16_t)code, nd_bit_test(now, code));
    memcpy(d->sw_state, now, sizeof(now));
  }
  if (nd_bit_test(d->desc.ev, EV_ABS)) {
    for (unsigned code = 0; code < NDC_INPUT_ABS_BITS; code++) {
      struct input_absinfo a;
      if (nd_bit_test(d->desc.abs, code) &&
          (code < ABS_MT_SLOT || code > MT_LAST) &&
          ioctl(d->fd, EVIOCGABS(code), &a) == 0)
        queue_event(ctx, d, EV_ABS, (uint16_t)code, a.value);
    }
    struct input_absinfo slot;
    if (nd_bit_test(d->desc.abs, ABS_MT_SLOT) &&
        ioctl(d->fd, EVIOCGABS(ABS_MT_SLOT), &slot) == 0) {
      unsigned slots = (unsigned)slot.maximum + 1u;
      if (slot.maximum < 0 || slots > MT_MAX_SLOTS)
        slots = MT_MAX_SLOTS;
      struct {
        uint32_t code;
        int32_t values[MT_MAX_SLOTS];
      } mt[MT_LAST - MT_FIRST + 1];
      memset(mt, 0, sizeof(mt));
      for (unsigned c = MT_FIRST; c <= MT_LAST; c++) {
        mt[c - MT_FIRST].code = c;
        if (nd_bit_test(d->desc.abs, c))
          (void)ioctl(d->fd, EVIOCGMTSLOTS(sizeof(mt[0])), &mt[c - MT_FIRST]);
      }
      for (unsigned s = 0; s < slots; s++) {
        queue_event(ctx, d, EV_ABS, ABS_MT_SLOT, (int)s);
        for (unsigned c = MT_FIRST; c <= MT_LAST; c++)
          if (nd_bit_test(d->desc.abs, c))
            queue_event(ctx, d, EV_ABS, (uint16_t)c,
                        mt[c - MT_FIRST].values[s]);
      }
      queue_event(ctx, d, EV_ABS, ABS_MT_SLOT, slot.value);
    }
  }
  queue_event(ctx, d, EV_SYN, SYN_REPORT, 0);
}

static void erase_effects(struct nd_input_dev *d) {
  for (unsigned i = 0; i < FF_MAX_EFFECTS; i++) {
    if (d->effects[i] >= 0)
      (void)ioctl(d->fd, EVIOCRMFF, (int)d->effects[i]);
    d->effects[i] = -1;
  }
}

/* Forget everything the previous source knew about this device. */
static void end_device_session(struct nd_input_dev *d) {
  erase_effects(d);
  d->handle = 0;
  d->status = d->accepted = d->no_grab = 0;
  d->frame_count = 0;
}

static void scan_inputs(struct nd_input_context *ctx) {
  struct nd_input_dev *devs = ctx->devs;
  glob_t g = {0};
  if (glob("/dev/input/event*", 0, NULL, &g) != 0) {
    globfree(&g);
    return;
  }
  for (size_t i = 0; i < g.gl_pathc; i++) {
    struct stat st;
    if (stat(g.gl_pathv[i], &st) < 0)
      continue;
    int exists = 0, slot = -1;
    for (int j = 0; j < MAX_INPUT_DEVS; j++) {
      if (devs[j].fd < 0)
        slot = j;
      else if (devs[j].inode == st.st_ino && devs[j].rdev == st.st_rdev)
        exists = 1;
    }
    if (exists || slot < 0)
      continue;
    /* Write access carries LEDs and force feedback back to the device. */
    int fd = open(g.gl_pathv[i], O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      fd = open(g.gl_pathv[i], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      continue;
    struct ndc_input_device desc;
    if (own_device(fd) || !describe(fd, &desc) || fstat(fd, &st) < 0) {
      close(fd);
      continue;
    }
    struct nd_input_dev *d = &devs[slot];
    memset(d, 0, sizeof(*d));
    d->fd = fd;
    d->rule = ctx->rules
                  ? nd_input_rule_match(ctx->rules, ctx->receiver, desc.uuid)
                  : NULL;
    d->local =
        (d->rule && d->rule->deny) || !nd_input_device_strip(&desc, d->rule);
    d->desc = desc;
    d->cls = d->local ? 0 : classify_input(fd);
    d->rdev = st.st_rdev;
    d->inode = st.st_ino;
    d->keyboard = is_keyboard(fd);
    for (unsigned e = 0; e < FF_MAX_EFFECTS; e++)
      d->effects[e] = -1;
    snprintf(d->path, sizeof(d->path), "%s", g.gl_pathv[i]);
    if (d->cls == NDC_DEV_TOUCHPAD) {
      read_abs(fd, ABS_X, &d->abs_x, &d->have_abs_x);
      read_abs(fd, ABS_Y, &d->abs_y, &d->have_abs_y);
      read_abs(fd, ABS_MT_POSITION_X, &d->mt_x, &d->have_mt_x);
      read_abs(fd, ABS_MT_POSITION_Y, &d->mt_y, &d->have_mt_y);
      read_abs(fd, ABS_PRESSURE, &d->pressure, &d->have_pressure);
      read_abs(fd, ABS_MT_PRESSURE, &d->mt_pressure, &d->have_mt_pressure);
    }
    set_grab(d, wants_grab(ctx, d));
    char uuid[ND_UUID_TEXT];
    nd_uuid_format(uuid, desc.uuid);
    const char *verdict = !d->rule           ? ""
                          : d->rule->deny    ? ", kept local by rule "
                          : d->local         ? ", nothing left after rule "
                          : d->rule->no_grab ? ", not grabbed by rule "
                                             : ", filtered by rule ";
    fprintf(stderr, "input attached: %s (%s) input_device=%s%s%s\n", desc.name,
            d->path, uuid, verdict, d->rule ? d->rule->match : "");
    announce(ctx, d);
  }
  globfree(&g);
}

static int scale_abs(int v, const struct input_absinfo *a, int outmax) {
  if (!a || a->maximum <= a->minimum)
    return v;
  if (v <= a->minimum)
    return 0;
  if (v >= a->maximum)
    return outmax;
  int64_t num = (int64_t)(v - a->minimum) * outmax;
  return (int)(num / (a->maximum - a->minimum));
}

static int touchpad_abs_value(struct nd_input_dev *d, uint16_t code, int v,
                              int *supported) {
  *supported = 1;
  switch (code) {
  case ABS_X:
    return d->have_abs_x ? scale_abs(v, &d->abs_x, 10000) : v;
  case ABS_Y:
    return d->have_abs_y ? scale_abs(v, &d->abs_y, 7000) : v;
  case ABS_MT_POSITION_X:
    return d->have_mt_x ? scale_abs(v, &d->mt_x, 10000) : v;
  case ABS_MT_POSITION_Y:
    return d->have_mt_y ? scale_abs(v, &d->mt_y, 7000) : v;
  case ABS_PRESSURE:
    return d->have_pressure ? scale_abs(v, &d->pressure, 255) : v;
  case ABS_MT_PRESSURE:
    return d->have_mt_pressure ? scale_abs(v, &d->mt_pressure, 255) : v;
  case ABS_MT_SLOT:
  case ABS_MT_TRACKING_ID:
  case ABS_MT_TOUCH_MAJOR:
  case ABS_MT_TOUCH_MINOR:
  case ABS_MT_WIDTH_MAJOR:
  case ABS_MT_WIDTH_MINOR:
  case ABS_MT_ORIENTATION:
#ifdef ABS_MT_TOOL_TYPE
  case ABS_MT_TOOL_TYPE:
#endif
#ifdef ABS_MT_DISTANCE
  case ABS_MT_DISTANCE:
#endif
    return v;
  default:
    *supported = 0;
    return v;
  }
}

static int escape_pressed(struct nd_input_state *state, int keyboard,
                          unsigned code, int value) {
  if (!keyboard || value != 1 || (code >= BTN_MISC && code < KEY_OK))
    return 0;
  if (code != KEY_ESC) {
    state->escape_count = 0;
    return 0;
  }
  return ++state->escape_count == 5;
}

int nd_input_key(struct nd_input_state *state, struct nd_input_keys *device,
                 unsigned cls, int keyboard, unsigned code, int value) {
  if (code >= KEY_CNT || (value != 0 && value != 1) || cls < 1 || cls > 2)
    return 0;
  if (device->down[code] == value)
    return 0;
  device->down[code] = (unsigned char)value;
  if (escape_pressed(state, keyboard, code, value))
    return 2;
  unsigned short *held = &state->held[cls - 1][code];
  if (value)
    return ++*held == 1;
  if (!*held)
    return 0;
  return --*held == 0;
}

int nd_input_terminal_enter(struct nd_input_terminal *terminal, int fd) {
  if (terminal->active)
    return 0;
  if (tcgetattr(fd, &terminal->saved) < 0)
    return -1;
  struct termios raw = terminal->saved;
  cfmakeraw(&raw);
  /* Only input is raw; keep normal newline formatting for diagnostics. */
  raw.c_oflag = terminal->saved.c_oflag;
  raw.c_cc[VMIN] = 0;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(fd, TCSAFLUSH, &raw) < 0)
    return -1;
  terminal->fd = fd;
  terminal->active = 1;
  return 0;
}
void nd_input_terminal_restore(struct nd_input_terminal *terminal) {
  if (!terminal->active)
    return;
  (void)tcsetattr(terminal->fd, TCSAFLUSH, &terminal->saved);
  terminal->active = 0;
}

static void release_input(struct nd_input_context *ctx,
                          struct nd_input_state *state,
                          struct nd_input_dev *device) {
  if (!device->cls)
    return;
  for (unsigned code = 0; code < KEY_CNT; code++) {
    if (device->keys.down[code] &&
        nd_input_key(state, &device->keys, device->cls, 0, code, 0) == 1)
      (void)send_input(ctx, device->cls, EV_KEY, (uint16_t)code, 0);
  }
  if (device->cls == NDC_DEV_TOUCHPAD) {
    for (int slot = 0; slot < 16; slot++) {
      (void)send_input(ctx, device->cls, EV_ABS, ABS_MT_SLOT, slot);
      (void)send_input(ctx, device->cls, EV_ABS, ABS_MT_TRACKING_ID, -1);
    }
    (void)send_input(ctx, device->cls, EV_ABS, ABS_PRESSURE, 0);
  }
  (void)send_input(ctx, device->cls, EV_SYN, SYN_REPORT, 0);
}
static void remove_input(struct nd_input_context *ctx,
                         struct nd_input_state *state,
                         struct nd_input_dev *device) {
  if (ctx->devices) {
    /* Destroying the mirror releases whatever it held down. */
    if (device->handle) {
      struct ndc_input_remove remove = {.handle = htons(device->handle)};
      (void)send_msg(ctx, NDC_INPUT_REMOVE, &remove, sizeof(remove));
    }
  } else {
    release_input(ctx, state, device);
  }
  end_device_session(device);
  if (device->keyboard)
    state->escape_count = 0;
  set_grab(device, 0);
  close(device->fd);
  device->fd = -1;
  fprintf(stderr, "input detached: %s\n", device->path);
}
static uint64_t input_clock_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* Per-device session: frames go to the source as they are. 1 = local quit. */
static int device_event(struct nd_input_context *ctx,
                        struct nd_input_state *state, struct nd_input_dev *d,
                        const struct input_event *ev) {
  if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
    d->frame_count = 0;
    d->dropped = 1;
    state->escape_count = 0;
    return 0;
  }
  if (d->dropped) {
    if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
      resync_device(ctx, d);
      d->dropped = 0;
    }
    return 0;
  }
  if (ev->type == EV_KEY) {
    /* The source's own autorepeat replaces the device's. */
    if (ev->code >= KEY_CNT || ev->value == 2)
      return 0;
    if (escape_pressed(state, d->keyboard, ev->code, ev->value))
      return 1;
    d->keys.down[ev->code] = (unsigned char)!!ev->value;
  } else if (ev->type == EV_SW && ev->code < NDC_INPUT_SW_BITS) {
    if (ev->value)
      nd_bit_set(d->sw_state, ev->code);
    else
      nd_bit_clear(d->sw_state, ev->code);
  } else if (ev->type != EV_SYN && ev->type != EV_REL && ev->type != EV_ABS &&
             ev->type != EV_MSC) {
    return 0;
  }
  queue_event(ctx, d, ev->type, ev->code, ev->value);
  return 0;
}

/* Merged keyboard/mouse and touchpad session. 1 = local quit. */
static int legacy_event(struct nd_input_context *ctx,
                        struct nd_input_state *state, struct nd_input_dev *d,
                        const struct input_event *ev) {
  if (!d->cls)
    return 0;
  if (ev->type == EV_SYN && ev->code == SYN_DROPPED) {
    release_input(ctx, state, d);
    d->dropped = 1;
    state->escape_count = 0;
    return 0;
  }
  if (d->dropped) {
    if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
      unsigned long keys[NBITS(KEY_CNT)] = {0};
      if (ioctl(d->fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
        return -1;
      for (unsigned key = 0; key < KEY_CNT; key++) {
        if (TEST_BIT(keys, key) &&
            !nd_input_rule_drops(d->rule, EV_KEY, (uint16_t)key) &&
            nd_input_key(state, &d->keys, d->cls, 0, key, 1) == 1)
          (void)send_input(ctx, d->cls, EV_KEY, (uint16_t)key, 1);
      }
      (void)send_input(ctx, d->cls, EV_SYN, SYN_REPORT, 0);
      d->dropped = 0;
    }
    return 0;
  }
  if (ev->type != EV_SYN && nd_input_rule_drops(d->rule, ev->type, ev->code))
    return 0;
  if (ev->type == EV_KEY) {
    int action =
        nd_input_key(state, &d->keys, d->cls, d->keyboard, ev->code, ev->value);
    if (action == 2)
      return 1;
    if (action != 1)
      return 0;
  }
  if (ev->type != EV_SYN && ev->type != EV_KEY && ev->type != EV_REL &&
      ev->type != EV_ABS)
    return 0;
  int value = ev->value;
  if (d->cls == NDC_DEV_KBM && ev->type == EV_ABS)
    return 0;
  if (d->cls == NDC_DEV_TOUCHPAD) {
    if (ev->type == EV_REL)
      return 0;
    if (ev->type == EV_ABS) {
      int supported;
      value = touchpad_abs_value(d, ev->code, value, &supported);
      if (!supported)
        return 0;
    }
  }
  (void)send_input(ctx, d->cls, ev->type, ev->code, value);
  return 0;
}

static void *input_main(void *opaque) {
  struct nd_input_context *ctx = opaque;
  struct nd_input_dev *devs = ctx->devs;
  struct nd_input_state state = {0};
  unsigned generation = 0, tty_escapes = 0;
  uint64_t next_scan = 0;
  while (atomic_load(&ctx->running) && !atomic_load(&ctx->quit)) {
    pthread_mutex_lock(&ctx->send_mutex);
    if (generation != ctx->generation) {
      /* Remote sessions change independently of the local exit sequence. */
      memset(state.held, 0, sizeof(state.held));
      for (int i = 0; i < MAX_INPUT_DEVS; i++) {
        memset(&devs[i].keys, 0, sizeof(devs[i].keys));
        if (devs[i].fd >= 0)
          end_device_session(&devs[i]);
      }
      generation = ctx->generation;
      if (ctx->forward && ctx->devices) {
        struct ndc_input_receiver receiver;
        memcpy(receiver.uuid, ctx->receiver, sizeof(receiver.uuid));
        (void)send_msg(ctx, NDC_INPUT_RECEIVER, &receiver, sizeof(receiver));
        for (int i = 0; i < MAX_INPUT_DEVS; i++)
          if (devs[i].fd >= 0)
            announce(ctx, &devs[i]);
      }
    }
    if (ctx->prompting)
      nd_input_terminal_restore(&ctx->terminal);
    else if (ctx->terminal.fd >= 0)
      (void)nd_input_terminal_enter(&ctx->terminal, ctx->terminal.fd);
    if (input_clock_ms() >= next_scan) {
      for (int i = 0; i < MAX_INPUT_DEVS; i++) {
        struct stat st;
        if (devs[i].fd >= 0 &&
            (stat(devs[i].path, &st) < 0 || st.st_ino != devs[i].inode ||
             st.st_rdev != devs[i].rdev))
          remove_input(ctx, &state, &devs[i]);
      }
      scan_inputs(ctx);
      next_scan = input_clock_ms() + 1000;
    }
    int keyboards = 0;
    for (int i = 0; i < MAX_INPUT_DEVS; i++) {
      if (devs[i].fd < 0)
        continue;
      set_grab(&devs[i], wants_grab(ctx, &devs[i]));
      keyboards += devs[i].keyboard && !devs[i].local;
    }
    ctx->paused = ctx->prompting;
    pthread_cond_broadcast(&ctx->changed);
    struct pollfd pfds[MAX_INPUT_DEVS + 1];
    for (int i = 0; i < MAX_INPUT_DEVS; i++)
      pfds[i] = (struct pollfd){.fd = devs[i].local ? -1 : devs[i].fd,
                                .events = POLLIN};
    pfds[MAX_INPUT_DEVS] = (struct pollfd){
        .fd = ctx->terminal.active ? ctx->terminal.fd : -1, .events = POLLIN};
    pthread_mutex_unlock(&ctx->send_mutex);
    int pr = poll(pfds, MAX_INPUT_DEVS + 1, 100);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    pthread_mutex_lock(&ctx->send_mutex);
    /* Session/prompt state may have changed while polling. */
    if (generation != ctx->generation || ctx->prompting != ctx->paused) {
      pthread_mutex_unlock(&ctx->send_mutex);
      continue;
    }
    if (!ctx->prompting && ctx->terminal.active &&
        (pfds[MAX_INPUT_DEVS].revents & POLLIN)) {
      unsigned char bytes[128];
      ssize_t n = read(ctx->terminal.fd, bytes, sizeof(bytes));
      for (ssize_t i = 0; !keyboards && i < n; i++) {
        tty_escapes = bytes[i] == 27 ? tty_escapes + 1 : 0;
        if (tty_escapes == 5)
          atomic_store(&ctx->quit, 1);
      }
    }
    int per_device = ctx->forward && ctx->devices;
    for (int i = 0; i < MAX_INPUT_DEVS && !atomic_load(&ctx->quit); i++) {
      struct nd_input_dev *d = &devs[i];
      if (d->fd < 0 || d->local)
        continue;
      if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
        remove_input(ctx, &state, d);
        continue;
      }
      if (!(pfds[i].revents & POLLIN))
        continue;
      /* Bound each batch so a busy mouse cannot starve shutdown/hotplug checks.
       */
      for (int batch = 0; batch < 128 && !atomic_load(&ctx->quit); batch++) {
        struct input_event ev;
        ssize_t n = read(d->fd, &ev, sizeof(ev));
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
          break;
        if (n < 0 && errno == EINTR)
          continue;
        if (n != sizeof(ev)) {
          remove_input(ctx, &state, d);
          break;
        }
        if (ctx->prompting) {
          if (ev.type == EV_KEY && d->cls &&
              nd_input_key(&state, &d->keys, d->cls, d->keyboard, ev.code,
                           ev.value) == 2)
            atomic_store(&ctx->quit, 1);
          continue;
        }
        int r = per_device ? device_event(ctx, &state, d, &ev)
                           : legacy_event(ctx, &state, d, &ev);
        if (r > 0)
          atomic_store(&ctx->quit, 1);
        if (r) {
          if (r < 0)
            remove_input(ctx, &state, d);
          break;
        }
      }
    }
    pthread_mutex_unlock(&ctx->send_mutex);
  }
  if (atomic_load(&ctx->running) && !atomic_load(&ctx->quit))
    atomic_store(&ctx->quit, 1);
  pthread_mutex_lock(&ctx->send_mutex);
  for (int i = 0; i < MAX_INPUT_DEVS; i++)
    if (devs[i].fd >= 0)
      remove_input(ctx, &state, &devs[i]);
  if (ctx->channel)
    shutdown(ctx->channel->fd, SHUT_RDWR);
  nd_input_terminal_restore(&ctx->terminal);
  ctx->paused = 1;
  atomic_store(&ctx->running, 0);
  pthread_cond_broadcast(&ctx->changed);
  pthread_mutex_unlock(&ctx->send_mutex);
  if (atomic_load(&ctx->quit))
    pthread_kill(ctx->owner, SIGUSR1);
  return NULL;
}

static struct nd_input_dev *find_handle(struct nd_input_context *ctx,
                                        uint16_t handle) {
  for (int i = 0; handle && i < MAX_INPUT_DEVS; i++)
    if (ctx->devs[i].fd >= 0 && ctx->devs[i].handle == handle)
      return &ctx->devs[i];
  return NULL;
}

static void write_event(struct nd_input_dev *d, uint16_t type, uint16_t code,
                        int value) {
  struct input_event ev = {.type = type, .code = code, .value = value};
  ssize_t n;
  do {
    n = write(d->fd, &ev, sizeof(ev));
  } while (n < 0 && errno == EINTR);
}

static void apply_effect(struct nd_input_dev *d,
                         const struct ndc_input_effect *wire) {
  int id = (int16_t)ntohs((uint16_t)wire->id);
  if (id < 0 || id >= FF_MAX_EFFECTS)
    return;
  if (!wire->type) {
    if (d->effects[id] >= 0)
      (void)ioctl(d->fd, EVIOCRMFF, (int)d->effects[id]);
    d->effects[id] = -1;
    return;
  }
  struct ff_effect effect;
  if (nd_input_effect_decode(&effect, wire) < 0 ||
      !nd_bit_test(d->desc.ff, effect.type))
    return;
  effect.id = d->effects[id];
  if (ioctl(d->fd, EVIOCSFF, &effect) == 0)
    d->effects[id] = effect.id;
  else
    fprintf(stderr, "cannot upload force feedback to %s: %s\n", d->path,
            strerror(errno));
}

int nd_input_output(struct nd_input_context *ctx, uint16_t type,
                    const void *payload, uint32_t len) {
  int rc = 0;
  pthread_mutex_lock(&ctx->send_mutex);
  if (type == NDC_INPUT_STATUS && len == sizeof(struct ndc_input_status)) {
    struct ndc_input_status status;
    memcpy(&status, payload, sizeof(status));
    struct nd_input_dev *d = find_handle(ctx, ntohs(status.handle));
    if (d && !d->status) {
      uint16_t flags = ntohs(status.flags);
      d->status = 1;
      d->accepted = !!(flags & NDC_INPUT_ACCEPTED);
      d->no_grab = !!(flags & NDC_INPUT_NO_GRAB);
      fprintf(stderr, "input %s: %s\n", d->desc.name,
              !d->accepted ? "kept local, the source denied it"
              : d->no_grab || (d->rule && d->rule->no_grab)
                  ? "forwarded without grabbing"
                  : "forwarded");
    }
  } else if (type == NDC_INPUT_OUTPUT &&
             len == sizeof(struct ndc_input_output)) {
    struct ndc_input_output output;
    memcpy(&output, payload, sizeof(output));
    struct nd_input_dev *d = find_handle(ctx, ntohs(output.handle));
    uint16_t ev_type = ntohs(output.event.type),
             code = ntohs(output.event.code);
    int value = (int32_t)ntohl((uint32_t)output.event.value);
    /* Only what this receiver announced; the source cannot reach LEDs or
     * effects a rule here dropped. */
    if (!d || !d->accepted)
      ;
    else if (ev_type == EV_LED && code < NDC_INPUT_LED_BITS &&
             nd_bit_test(d->desc.led, code))
      write_event(d, EV_LED, code, value);
    else if (ev_type == EV_FF && code < FF_MAX_EFFECTS && d->effects[code] >= 0)
      write_event(d, EV_FF, (uint16_t)d->effects[code], value);
    else if (ev_type == EV_FF && (code == FF_GAIN || code == FF_AUTOCENTER) &&
             nd_bit_test(d->desc.ff, code))
      write_event(d, EV_FF, code, value);
  } else if (type == NDC_INPUT_EFFECT &&
             len == sizeof(struct ndc_input_effect)) {
    struct ndc_input_effect effect;
    memcpy(&effect, payload, sizeof(effect));
    struct nd_input_dev *d = find_handle(ctx, ntohs(effect.handle));
    if (d && d->accepted && nd_bit_test(d->desc.ev, EV_FF))
      apply_effect(d, &effect);
  } else {
    rc = -1;
  }
  pthread_mutex_unlock(&ctx->send_mutex);
  return rc;
}

int nd_input_start(struct nd_input_context *ctx, int grab,
                   const struct nd_input_rules *rules) {
  memset(ctx, 0, sizeof(*ctx));
  ctx->channel = NULL;
  ctx->grab = grab;
  ctx->rules = rules;
  ctx->owner = pthread_self();
  ctx->devs = calloc(MAX_INPUT_DEVS, sizeof(*ctx->devs));
  if (!ctx->devs)
    return -1;
  for (int i = 0; i < MAX_INPUT_DEVS; i++)
    ctx->devs[i].fd = -1;
  if (nd_input_receiver_uuid(ctx->receiver) < 0) {
    /* Rules naming this receiver cannot match across restarts. */
    randombytes_buf(ctx->receiver, sizeof(ctx->receiver));
    ctx->receiver[6] = (uint8_t)((ctx->receiver[6] & 0x0f) | 0x80);
    ctx->receiver[8] = (uint8_t)((ctx->receiver[8] & 0x3f) | 0x80);
    fprintf(stderr, "warning: no machine id; this receiver's id changes on "
                    "every start\n");
  }
  ctx->terminal.fd =
      open("/dev/tty", O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
  pthread_mutex_init(&ctx->send_mutex, NULL);
  pthread_cond_init(&ctx->changed, NULL);
  atomic_init(&ctx->running, 1);
  atomic_init(&ctx->quit, 0);
  int error = pthread_create(&ctx->thread, NULL, input_main, ctx);
  if (error) {
    if (ctx->terminal.fd >= 0)
      close(ctx->terminal.fd);
    pthread_mutex_destroy(&ctx->send_mutex);
    pthread_cond_destroy(&ctx->changed);
    free(ctx->devs);
    ctx->devs = NULL;
    errno = error;
    return -1;
  }
  ctx->started = 1;
  char id[ND_UUID_TEXT];
  nd_uuid_format(id, ctx->receiver);
  fprintf(stderr, "receiver id %s\n", id);
  fprintf(stderr,
          "Press Escape five times consecutively to shut down the receiver.\n");
  return 0;
}
void nd_input_session(struct nd_input_context *ctx, struct nd_channel *channel,
                      int forward, int devices) {
  pthread_mutex_lock(&ctx->send_mutex);
  ctx->channel = channel;
  ctx->forward = forward;
  ctx->devices = forward && devices;
  ctx->generation++;
  if (channel && atomic_load(&ctx->quit))
    shutdown(channel->fd, SHUT_RDWR);
  pthread_mutex_unlock(&ctx->send_mutex);
}
void nd_input_prompt(struct nd_input_context *ctx, int prompting) {
  pthread_mutex_lock(&ctx->send_mutex);
  ctx->prompting = prompting;
  ctx->generation++;
  while (prompting && !ctx->paused && atomic_load(&ctx->running))
    pthread_cond_wait(&ctx->changed, &ctx->send_mutex);
  pthread_mutex_unlock(&ctx->send_mutex);
}
void nd_input_stop(struct nd_input_context *ctx) {
  if (!ctx->started)
    return;
  atomic_store(&ctx->running, 0);
  pthread_join(ctx->thread, NULL);
  if (ctx->terminal.fd >= 0)
    close(ctx->terminal.fd);
  pthread_mutex_destroy(&ctx->send_mutex);
  pthread_cond_destroy(&ctx->changed);
  free(ctx->devs);
  ctx->devs = NULL;
  ctx->started = 0;
}
