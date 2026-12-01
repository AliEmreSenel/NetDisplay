// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "common.h"
#include "input_device.h"
#include "input_mirror.h"
#include "input_receiver.h"
#include "session.h"
#include <linux/uinput.h>
#include <poll.h>
#include <sodium.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>

/* The guest is linked without libsodium or the session layer. Its session
 * is never sealed, so plaintext framing is the whole transport. */
int ndc_send_msg(struct nd_channel *ch, uint16_t type, const void *payload,
                 uint32_t len) {
  if (ch->sealed) {
    errno = ENOSYS;
    return -1;
  }
  return ndc_send_plain(ch->fd, type, payload, len);
}
/* Device ids need only be deterministic here, not cryptographic. */
int crypto_generichash(unsigned char *out, size_t outlen,
                       const unsigned char *in, unsigned long long inlen,
                       const unsigned char *key, size_t keylen) {
  (void)key;
  (void)keylen;
  uint64_t hash = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < outlen; i++) {
    for (unsigned long long j = 0; j < inlen; j++)
      hash = (hash ^ in[j]) * 0x100000001b3ull;
    hash = (hash ^ i) * 0x100000001b3ull;
    out[i] = (unsigned char)(hash >> 56);
  }
  return 0;
}
/* The guest has no machine id, so the receiver id comes from here. */
void randombytes_buf(void *const buf, const size_t size) {
  for (size_t i = 0; i < size; i++)
    ((unsigned char *)buf)[i] = (unsigned char)(0xa5 ^ i);
}

static void finish(int ok) {
  puts(ok ? "NETDISPLAY INPUT VM PASS" : "NETDISPLAY INPUT VM FAIL");
  fflush(NULL);
  reboot(RB_POWER_OFF);
  _exit(ok ? 0 : 1);
}
#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "line %d: %s: %s\n", __LINE__, #x, strerror(errno));     \
      finish(0);                                                               \
    }                                                                          \
  } while (0)
static void wakeup(int signal_number) { (void)signal_number; }
static int create_device(int keyboard) {
  /* Readable, so LEDs set through the device's node can be observed. */
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0);
  if (keyboard) {
    const int keys[] = {KEY_A,     KEY_C,   KEY_SPACE,
                        KEY_ENTER, KEY_ESC, KEY_LEFTCTRL};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
      CHECK(ioctl(fd, UI_SET_KEYBIT, keys[i]) == 0);
    CHECK(ioctl(fd, UI_SET_EVBIT, EV_LED) == 0);
    CHECK(ioctl(fd, UI_SET_LEDBIT, LED_CAPSL) == 0);
    CHECK(ioctl(fd, UI_SET_LEDBIT, LED_NUML) == 0);
  } else {
    CHECK(ioctl(fd, UI_SET_EVBIT, EV_REL) == 0);
    CHECK(ioctl(fd, UI_SET_RELBIT, REL_X) == 0);
    CHECK(ioctl(fd, UI_SET_RELBIT, REL_Y) == 0);
    CHECK(ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) == 0);
  }
  struct uinput_setup setup = {.id = {.bustype = BUS_USB,
                                      .vendor = 0x4e44,
                                      .product = keyboard ? 10 : 11,
                                      .version = 0x0509}};
  snprintf(setup.name, sizeof(setup.name), "NetDisplay test %s",
           keyboard ? "keyboard" : "mouse");
  CHECK(ioctl(fd, UI_DEV_SETUP, &setup) == 0);
  CHECK(ioctl(fd, UI_DEV_CREATE) == 0);
  return fd;
}
static void event(int fd, uint16_t type, uint16_t code, int value) {
  struct input_event events[2] = {{.type = type, .code = code, .value = value},
                                  {.type = EV_SYN, .code = SYN_REPORT}};
  CHECK(write(fd, events, sizeof(events)) == sizeof(events));
}
static int expect(int fd, uint16_t type, uint16_t code, int value,
                  int timeout) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  long long end =
      (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000 + timeout;
  for (;;) {
    clock_gettime(CLOCK_MONOTONIC, &now);
    int remaining =
        (int)(end - ((long long)now.tv_sec * 1000 + now.tv_nsec / 1000000));
    if (remaining <= 0)
      return 0;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int ready = poll(&p, 1, remaining);
    if (ready < 0 && errno == EINTR)
      continue;
    if (ready <= 0)
      return 0;
    struct ndc_input input;
    uint32_t length = sizeof(input);
    uint16_t message;
    if (ndc_recv_plain(fd, &message, &input, &length) <= 0)
      return 0;
    CHECK(message == NDC_INPUT && length == sizeof(input));
    if (ntohs(input.type) == type && ntohs(input.code) == code &&
        (int32_t)ntohl((uint32_t)input.value) == value)
      return 1;
  }
}
/* Per-device sessions. The source half runs in this process too: messages
 * the receiver sends go through the source's mirror, and the mirror's
 * replies go back through the receiver's handler. */
static struct nd_input_mirror mirror;
static int source_fd = -1, receiver_fd = -1;
static unsigned gamepad_announcements, secret_announcements, tilt_sent;

static int mirror_send(void *opaque, uint16_t type, const void *payload,
                       uint32_t len) {
  (void)opaque;
  return ndc_send_plain(source_fd, type, payload, len) < 0;
}

static void pump(struct nd_input_context *input, int timeout) {
  struct pollfd p[2 + NDC_INPUT_MAX_DEVICES];
  p[0] = (struct pollfd){.fd = source_fd, .events = POLLIN};
  p[1] = (struct pollfd){.fd = receiver_fd, .events = POLLIN};
  nfds_t n = 2 + nd_input_mirror_pollfds(&mirror, p + 2, NDC_INPUT_MAX_DEVICES);
  if (poll(p, n, timeout) <= 0)
    return;
  for (nfds_t i = 2; i < n; i++)
    if (p[i].revents & POLLIN)
      CHECK(nd_input_mirror_output(&mirror, p[i].fd) == 0);
  uint8_t b[NDC_MAX_PAYLOAD];
  uint32_t len = sizeof(b);
  uint16_t type;
  if (p[0].revents & POLLIN) {
    CHECK(ndc_recv_plain(source_fd, &type, b, &len) > 0);
    if (type == NDC_INPUT_DEVICE && len == sizeof(struct ndc_input_device)) {
      const char *name = ((struct ndc_input_device *)b)->name;
      gamepad_announcements += !strcmp(name, "NetDisplay test gamepad");
      secret_announcements += !strcmp(name, "NetDisplay test secret");
    }
    for (uint32_t at = 4; type == NDC_INPUT_EVENTS && at + 8 <= len; at += 8) {
      struct ndc_input_event e;
      memcpy(&e, b + at, sizeof(e));
      tilt_sent += ntohs(e.type) == EV_ABS && ntohs(e.code) == ABS_TILT_X;
    }
    if (nd_input_mirror_message(&mirror, type, b, len) < 0) {
      fprintf(stderr, "source refused message type %u\n", (unsigned)type);
      CHECK(!"message accepted");
    }
  }
  len = sizeof(b);
  if (p[1].revents & POLLIN) {
    CHECK(ndc_recv_plain(receiver_fd, &type, b, &len) > 0);
    CHECK(nd_input_output(input, type, b, len) == 0);
  }
}
static long long now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void settle(struct nd_input_context *input, int ms) {
  for (long long end = now_ms() + ms; now_ms() < end;)
    pump(input, 10);
}
/* Evaluates condition once per round; it may consume events. */
#define WAIT(input, condition)                                                 \
  do {                                                                         \
    long long end_ = now_ms() + 3000;                                          \
    int met_;                                                                  \
    while (!(met_ = !!(condition)) && now_ms() < end_)                         \
      pump(input, 10);                                                         \
    if (!met_) {                                                               \
      fprintf(stderr, "line %d: timed out: %s\n", __LINE__, #condition);       \
      finish(0);                                                               \
    }                                                                          \
  } while (0)

static const struct nd_input_mirror_device *mirrored(const char *name) {
  for (unsigned i = 0; i < NDC_INPUT_MAX_DEVICES; i++)
    if (mirror.devices[i].used && !strcmp(mirror.devices[i].name, name))
      return &mirror.devices[i];
  return NULL;
}
/* The receiver's device, or the source's mirror of it, which has the same
 * name and ids. Returns a nonblocking descriptor or -1. */
static int open_node(const char *name, int mirror_node, char *path,
                     size_t path_size) {
  for (int i = 0; i < 64; i++) {
    char node[32], found[128] = "", phys[64] = "";
    snprintf(node, sizeof(node), "/dev/input/event%d", i);
    int fd = open(node, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
      continue;
    (void)ioctl(fd, EVIOCGNAME(sizeof(found)), found);
    (void)ioctl(fd, EVIOCGPHYS(sizeof(phys)), phys);
    if (!strcmp(found, name) &&
        !strncmp(phys, "netdisplay-input/", 17) == !!mirror_node) {
      if (path)
        snprintf(path, path_size, "%s", node);
      return fd;
    }
    close(fd);
  }
  return -1;
}
/* 1 when another reader holds an exclusive grab on the receiver's device. */
static int grabbed(const char *name) {
  int fd = open_node(name, 0, NULL, 0);
  CHECK(fd >= 0);
  int busy = ioctl(fd, EVIOCGRAB, 1) < 0 && errno == EBUSY;
  if (!busy)
    CHECK(ioctl(fd, EVIOCGRAB, 0) == 0);
  close(fd);
  return busy;
}
/* 1 on the wanted event, -1 if the forbidden key came first, 0 if neither
 * has arrived yet. */
static int next_event(int fd, uint16_t type, uint16_t code, int value,
                      int forbidden) {
  struct input_event ev;
  while (read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
    if (ev.type == EV_KEY && ev.code == forbidden)
      return -1;
    if (ev.type == type && ev.code == code && ev.value == value)
      return 1;
  }
  return 0;
}
#define WAIT_EVENT(input, fd, type, code, value, forbidden)                    \
  do {                                                                         \
    int got_ = 0;                                                              \
    WAIT(input, (got_ = next_event(fd, type, code, value, forbidden)) != 0);   \
    CHECK(got_ == 1);                                                          \
  } while (0)
/* 1 when the receiver set the wanted LED on its device, -1 if it set the
 * forbidden one first, 0 if neither has happened yet. */
static int uinput_led(int fd, uint16_t code, int value, uint16_t forbidden) {
  struct pollfd p = {.fd = fd, .events = POLLIN};
  struct input_event ev;
  while (poll(&p, 1, 0) == 1 &&
         read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
    if (ev.type == EV_LED && ev.code == forbidden)
      return -1;
    if (ev.type == EV_LED && ev.code == code && ev.value == value)
      return 1;
  }
  return 0;
}
/* Output the receiver wrote to one of its devices, seen by the uinput side. */
static int uinput_event(int fd, uint16_t type, uint16_t code, int value) {
  struct pollfd p = {.fd = fd, .events = POLLIN};
  struct input_event ev;
  while (poll(&p, 1, 0) == 1 &&
         read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev))
    if (ev.type == type && ev.code == code && ev.value == value)
      return 1;
  return 0;
}

static int finish_uinput(int fd, const char *name, uint16_t bustype,
                         uint16_t vendor, uint16_t product, uint32_t effects) {
  struct uinput_setup setup = {.id = {.bustype = bustype,
                                      .vendor = vendor,
                                      .product = product,
                                      .version = 0x0509},
                               .ff_effects_max = effects};
  snprintf(setup.name, sizeof(setup.name), "%s", name);
  CHECK(ioctl(fd, UI_DEV_SETUP, &setup) == 0);
  CHECK(ioctl(fd, UI_DEV_CREATE) == 0);
  return fd;
}
static void add_axis(int fd, uint16_t code, int minimum, int maximum, int fuzz,
                     int flat, int resolution) {
  struct uinput_abs_setup axis = {.code = code,
                                  .absinfo = {.minimum = minimum,
                                              .maximum = maximum,
                                              .fuzz = fuzz,
                                              .flat = flat,
                                              .resolution = resolution}};
  CHECK(ioctl(fd, UI_SET_ABSBIT, code) == 0);
  CHECK(ioctl(fd, UI_ABS_SETUP, &axis) == 0);
}
static int create_gamepad(void) {
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 &&
        ioctl(fd, UI_SET_EVBIT, EV_ABS) == 0 &&
        ioctl(fd, UI_SET_EVBIT, EV_FF) == 0);
  CHECK(ioctl(fd, UI_SET_KEYBIT, BTN_SOUTH) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, BTN_EAST) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, BTN_START) == 0);
  CHECK(ioctl(fd, UI_SET_FFBIT, FF_RUMBLE) == 0);
  add_axis(fd, ABS_X, -32768, 32767, 16, 128, 0);
  add_axis(fd, ABS_HAT0X, -1, 1, 0, 0, 0);
  return finish_uinput(fd, "NetDisplay test gamepad", BUS_USB, 0x045e, 0x0b12,
                       16);
}
static int create_pen(void) {
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 &&
        ioctl(fd, UI_SET_EVBIT, EV_ABS) == 0);
  CHECK(ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_PEN) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, BTN_STYLUS) == 0);
  CHECK(ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_POINTER) == 0);
  add_axis(fd, ABS_X, 0, 21600, 0, 0, 100);
  add_axis(fd, ABS_Y, 0, 13500, 0, 0, 100);
  add_axis(fd, ABS_PRESSURE, 0, 8191, 0, 0, 0);
  add_axis(fd, ABS_TILT_X, -64, 63, 0, 0, 57);
  return finish_uinput(fd, "NetDisplay test pen", BUS_USB, 0x056a, 0x0374, 0);
}
static int create_switch(const char *name, uint16_t code) {
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_SW) == 0 &&
        ioctl(fd, UI_SET_SWBIT, code) == 0);
  finish_uinput(fd, name, BUS_HOST, 0x4e44, code + 20, 0);
  event(fd, EV_SW, code, 1);
  return fd;
}
static int create_buttons(void) {
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0);
  CHECK(ioctl(fd, UI_SET_KEYBIT, KEY_SLEEP) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, KEY_WLAN) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, KEY_F20) == 0);
  return finish_uinput(fd, "NetDisplay test buttons", BUS_HOST, 0x4e44, 30, 0);
}
static int create_secret(void) {
  int fd = open("/dev/uinput", O_RDWR | O_CLOEXEC);
  CHECK(fd >= 0);
  CHECK(ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, KEY_1) == 0 &&
        ioctl(fd, UI_SET_KEYBIT, KEY_2) == 0);
  return finish_uinput(fd, "NetDisplay test secret", BUS_USB, 0x4e44, 12, 0);
}
static int has_bit(int fd, int type, unsigned code) {
  unsigned long bits[KEY_CNT / (8 * sizeof(unsigned long)) + 1] = {0};
  unsigned long word = 8 * sizeof(unsigned long);
  CHECK(ioctl(fd, EVIOCGBIT(type, sizeof(bits)), bits) >= 0);
  return (int)(bits[code / word] >> (code % word) & 1);
}
static void destroy(int fd) {
  CHECK(ioctl(fd, UI_DEV_DESTROY) == 0);
  close(fd);
}
static void device_rule(struct nd_input_rules *rules, const char *receiver,
                        const char *name, uint16_t bustype, uint16_t vendor,
                        uint16_t product, const char *verdict) {
  uint8_t uuid[NDC_UUID_SIZE];
  char text[ND_UUID_TEXT], rule[256], error[160];
  nd_input_device_uuid(uuid, bustype, vendor, product, 0x0509, name, "");
  nd_uuid_format(text, uuid);
  snprintf(rule, sizeof(rule), "%s%s%s %s", receiver ? receiver : "",
           receiver ? "/" : "", text, verdict);
  if (nd_input_rule_parse(rules, rule, error, sizeof(error)) < 0) {
    fprintf(stderr, "%s\n", error);
    CHECK(!"rule parsed");
  }
}

/* The hardware: honours force-feedback uploads and records playback. */
struct rumble {
  int fd;
  _Atomic int stop, uploaded, played, erased;
  struct ff_effect effect;
  int play_code, play_value;
};
static void *hardware_main(void *opaque) {
  struct rumble *r = opaque;
  while (!atomic_load(&r->stop)) {
    struct pollfd p = {.fd = r->fd, .events = POLLIN};
    struct input_event ev;
    if (poll(&p, 1, 50) != 1 || read(r->fd, &ev, sizeof(ev)) != sizeof(ev))
      continue;
    if (ev.type == EV_UINPUT && ev.code == UI_FF_UPLOAD) {
      struct uinput_ff_upload upload = {.request_id = (uint32_t)ev.value};
      if (ioctl(r->fd, UI_BEGIN_FF_UPLOAD, &upload) == 0) {
        r->effect = upload.effect;
        upload.retval = 0;
        (void)ioctl(r->fd, UI_END_FF_UPLOAD, &upload);
        atomic_store(&r->uploaded, 1);
      }
    } else if (ev.type == EV_UINPUT && ev.code == UI_FF_ERASE) {
      struct uinput_ff_erase erase = {.request_id = (uint32_t)ev.value};
      if (ioctl(r->fd, UI_BEGIN_FF_ERASE, &erase) == 0) {
        erase.retval = 0;
        (void)ioctl(r->fd, UI_END_FF_ERASE, &erase);
        atomic_store(&r->erased, 1);
      }
    } else if (ev.type == EV_FF && ev.code < FF_GAIN) {
      r->play_code = ev.code;
      r->play_value = ev.value;
      atomic_store(&r->played, 1);
    }
  }
  return NULL;
}
/* A game on the source. Uploading, and erasing on close, block until the
 * source answers, so the game runs beside the source's loop. */
struct game {
  char path[32];
  int fd, ok;
  _Atomic int done, release, closed;
};
static void *game_main(void *opaque) {
  struct game *g = opaque;
  g->fd = open(g->path, O_RDWR | O_CLOEXEC);
  struct ff_effect effect = {
      .type = FF_RUMBLE,
      .id = -1,
      .replay = {.length = 200},
      .u.rumble = {.strong_magnitude = 0x8000, .weak_magnitude = 0x2000}};
  g->ok = g->fd >= 0 && ioctl(g->fd, EVIOCSFF, &effect) == 0;
  struct input_event play = {
      .type = EV_FF, .code = (uint16_t)effect.id, .value = 1};
  g->ok = g->ok && write(g->fd, &play, sizeof(play)) == sizeof(play);
  atomic_store(&g->done, 1);
  while (!atomic_load(&g->release))
    usleep(10000);
  close(g->fd);
  atomic_store(&g->closed, 1);
  return NULL;
}

static void device_phase(struct nd_input_context *input,
                         struct nd_channel *channel, int sockets[2],
                         int keyboard) {
  receiver_fd = sockets[0];
  source_fd = sockets[1];
  char receiver[ND_UUID_TEXT];
  nd_uuid_format(receiver, input->receiver);
  struct nd_input_rules rules = {0};
  device_rule(&rules, NULL, "NetDisplay test lid", BUS_HOST, 0x4e44,
              SW_LID + 20, "deny");
  device_rule(&rules, NULL, "NetDisplay test buttons", BUS_HOST, 0x4e44, 30,
              "allow drop=KEY_SLEEP,KEY_WLAN grab=0");
  /* Rules can also name the receiver the device is on. */
  device_rule(&rules, "01234567-89ab-8cde-8f01-23456789abcd",
              "NetDisplay test tablet mode", BUS_HOST, 0x4e44,
              SW_TABLET_MODE + 20, "deny");
  device_rule(&rules, receiver, "NetDisplay test tablet mode", BUS_HOST, 0x4e44,
              SW_TABLET_MODE + 20, "allow");
  int lid = create_switch("NetDisplay test lid", SW_LID);
  int tablet = create_switch("NetDisplay test tablet mode", SW_TABLET_MODE);
  int buttons = create_buttons();
  int secret = create_secret();
  usleep(1200000);

  /* Drop what is left of the merged-device session. */
  struct pollfd pending = {.fd = source_fd, .events = POLLIN};
  while (poll(&pending, 1, 0) == 1) {
    uint8_t b[NDC_MAX_PAYLOAD];
    uint32_t len = sizeof(b);
    uint16_t type;
    CHECK(ndc_recv_plain(source_fd, &type, b, &len) > 0 && type == NDC_INPUT);
  }
  nd_input_mirror_init(&mirror, &rules, "vm", 1, mirror_send, NULL);
  nd_input_session(input, channel, 1, 1);
  WAIT(input, mirrored("NetDisplay test keyboard") &&
                  mirrored("NetDisplay test lid") &&
                  mirrored("NetDisplay test tablet mode") &&
                  mirrored("NetDisplay test buttons"));
  CHECK(mirror.have_receiver &&
        !memcmp(mirror.receiver, input->receiver, NDC_UUID_SIZE));
  CHECK(mirrored("NetDisplay test lid")->fd < 0);
  CHECK(mirrored("NetDisplay test keyboard")->fd >= 0 &&
        mirrored("NetDisplay test tablet mode")->fd >= 0);
  /* Grabs follow the source's decisions; denied devices stay local. */
  settle(input, 300);
  CHECK(grabbed("NetDisplay test keyboard") == 1);
  CHECK(grabbed("NetDisplay test lid") == 0);
  CHECK(grabbed("NetDisplay test buttons") == 0);
  CHECK(open_node("NetDisplay test lid", 1, NULL, 0) < 0);
  /* The receiver's own rules: the source never hears of a device denied
   * there, and grab=0 there keeps a forwarded device working locally. */
  event(secret, EV_KEY, KEY_1, 1);
  event(secret, EV_KEY, KEY_1, 0);
  settle(input, 200);
  CHECK(!secret_announcements && !mirrored("NetDisplay test secret"));
  CHECK(grabbed("NetDisplay test secret") == 0);
  CHECK(mirrored("NetDisplay test tablet mode")->fd >= 0 &&
        grabbed("NetDisplay test tablet mode") == 0);

  /* The mirror starts with the receiver's switch positions. */
  int tablet_mirror = open_node("NetDisplay test tablet mode", 1, NULL, 0);
  CHECK(tablet_mirror >= 0);
  unsigned long switches[1] = {0};
  CHECK(ioctl(tablet_mirror, EVIOCGSW(sizeof(switches)), switches) >= 0);
  CHECK(switches[0] >> SW_TABLET_MODE & 1);

  /* Dropped keys are neither advertised nor delivered. */
  int buttons_mirror = open_node("NetDisplay test buttons", 1, NULL, 0);
  CHECK(buttons_mirror >= 0);
  unsigned long keys[KEY_CNT / (8 * sizeof(unsigned long)) + 1] = {0};
  CHECK(ioctl(buttons_mirror, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) >= 0);
  unsigned long word = 8 * sizeof(unsigned long);
  CHECK(keys[KEY_F20 / word] >> (KEY_F20 % word) & 1);
  CHECK(!(keys[KEY_SLEEP / word] >> (KEY_SLEEP % word) & 1));
  event(buttons, EV_KEY, KEY_SLEEP, 1);
  event(buttons, EV_KEY, KEY_SLEEP, 0);
  event(buttons, EV_KEY, KEY_F20, 1);
  WAIT_EVENT(input, buttons_mirror, EV_KEY, KEY_F20, 1, KEY_SLEEP);
  event(buttons, EV_KEY, KEY_WLAN, 1);
  event(buttons, EV_KEY, KEY_F20, 0);
  WAIT_EVENT(input, buttons_mirror, EV_KEY, KEY_F20, 0, KEY_WLAN);

  /* Keys go to the keyboard's own mirror, and its LEDs come back. */
  int keyboard_mirror = open_node("NetDisplay test keyboard", 1, NULL, 0);
  CHECK(keyboard_mirror >= 0);
  event(keyboard, EV_KEY, KEY_C, 1);
  WAIT_EVENT(input, keyboard_mirror, EV_KEY, KEY_C, 1, -1);
  event(keyboard, EV_KEY, KEY_C, 0);
  WAIT_EVENT(input, keyboard_mirror, EV_KEY, KEY_C, 0, -1);
  struct input_event led[2] = {{.type = EV_LED, .code = LED_CAPSL, .value = 1},
                               {.type = EV_SYN, .code = SYN_REPORT}};
  CHECK(write(keyboard_mirror, led, sizeof(led)) == sizeof(led));
  WAIT(input, uinput_event(keyboard, EV_LED, LED_CAPSL, 1));
  /* An LED the receiver dropped is neither offered nor set, even when a
   * source asks for it anyway. */
  CHECK(has_bit(keyboard_mirror, EV_LED, LED_CAPSL) &&
        !has_bit(keyboard_mirror, EV_LED, LED_NUML));
  uint16_t keyboard_handle = mirrored("NetDisplay test keyboard")->handle;
  const struct {
    uint16_t code;
    int value;
  } forged[] = {{LED_NUML, 1}, {LED_CAPSL, 0}};
  for (unsigned i = 0; i < 2; i++) {
    struct ndc_input_output output = {
        .handle = htons(keyboard_handle),
        .event = {.type = htons(EV_LED),
                  .code = htons(forged[i].code),
                  .value = (int32_t)htonl((uint32_t)forged[i].value)}};
    CHECK(ndc_send_plain(source_fd, NDC_INPUT_OUTPUT, &output,
                         sizeof(output)) == 0);
  }
  int led_ = 0;
  WAIT(input, (led_ = uinput_led(keyboard, LED_CAPSL, 0, LED_NUML)) != 0);
  CHECK(led_ == 1);

  /* A hotplugged gamepad keeps its ids and axes, and rumbles. */
  int pad = create_gamepad();
  WAIT(input, mirrored("NetDisplay test gamepad") &&
                  mirrored("NetDisplay test gamepad")->fd >= 0);
  /* The receiver forwards nothing until it hears the source accepted. */
  settle(input, 200);
  struct game game = {.fd = -1};
  int pad_mirror = -1;
  WAIT(input, (pad_mirror = open_node("NetDisplay test gamepad", 1, game.path,
                                      sizeof(game.path))) >= 0);
  struct input_id id;
  CHECK(ioctl(pad_mirror, EVIOCGID, &id) == 0);
  CHECK(id.bustype == BUS_USB && id.vendor == 0x045e && id.product == 0x0b12 &&
        id.version == 0x0509);
  struct input_absinfo axis;
  CHECK(ioctl(pad_mirror, EVIOCGABS(ABS_X), &axis) == 0);
  CHECK(axis.minimum == -32768 && axis.maximum == 32767 && axis.fuzz == 16 &&
        axis.flat == 128);
  event(pad, EV_KEY, BTN_SOUTH, 1);
  WAIT_EVENT(input, pad_mirror, EV_KEY, BTN_SOUTH, 1, -1);
  event(pad, EV_ABS, ABS_X, -1234);
  WAIT_EVENT(input, pad_mirror, EV_ABS, ABS_X, -1234, -1);
  struct rumble rumble = {.fd = pad};
  pthread_t hardware, player;
  CHECK(pthread_create(&hardware, NULL, hardware_main, &rumble) == 0);
  CHECK(pthread_create(&player, NULL, game_main, &game) == 0);
  WAIT(input, atomic_load(&game.done) && atomic_load(&rumble.played));
  CHECK(game.ok && atomic_load(&rumble.uploaded));
  CHECK(rumble.effect.type == FF_RUMBLE &&
        rumble.effect.u.rumble.strong_magnitude == 0x8000 &&
        rumble.effect.u.rumble.weak_magnitude == 0x2000);
  CHECK(rumble.play_code == rumble.effect.id && rumble.play_value == 1);
  /* Closing the game erases its effect on the real device as well. */
  atomic_store(&game.release, 1);
  WAIT(input, atomic_load(&game.closed) && atomic_load(&rumble.erased));
  CHECK(pthread_join(player, NULL) == 0);
  /* The receiver never announces the source's mirrors back to it. */
  CHECK(gamepad_announcements == 1);

  /* A pen keeps its ranges, resolution and properties. */
  int pen = create_pen();
  int pen_mirror = -1;
  WAIT(input, (pen_mirror = open_node("NetDisplay test pen", 1, NULL, 0)) >= 0);
  settle(input, 200);
  CHECK(ioctl(pen_mirror, EVIOCGABS(ABS_PRESSURE), &axis) == 0 &&
        axis.maximum == 8191);
  CHECK(ioctl(pen_mirror, EVIOCGABS(ABS_X), &axis) == 0 &&
        axis.maximum == 21600 && axis.resolution == 100);
  unsigned long props[1] = {0};
  CHECK(ioctl(pen_mirror, EVIOCGPROP(sizeof(props)), props) >= 0 &&
        (props[0] >> INPUT_PROP_POINTER & 1));
  /* The receiver dropped tilt: not announced, and never sent. */
  CHECK(has_bit(pen_mirror, EV_ABS, ABS_PRESSURE) &&
        !has_bit(pen_mirror, EV_ABS, ABS_TILT_X));
  struct input_event stroke[] = {
      {.type = EV_KEY, .code = BTN_TOOL_PEN, .value = 1},
      {.type = EV_ABS, .code = ABS_TILT_X, .value = 20},
      {.type = EV_ABS, .code = ABS_X, .value = 5000},
      {.type = EV_ABS, .code = ABS_PRESSURE, .value = 2000},
      {.type = EV_SYN, .code = SYN_REPORT}};
  CHECK(write(pen, stroke, sizeof(stroke)) == sizeof(stroke));
  WAIT_EVENT(input, pen_mirror, EV_ABS, ABS_PRESSURE, 2000, -1);
  CHECK(!tilt_sent);

  /* Unplugging a device removes its mirror. */
  close(pad_mirror);
  atomic_store(&rumble.stop, 1);
  CHECK(pthread_join(hardware, NULL) == 0);
  destroy(pad);
  WAIT(input, !mirrored("NetDisplay test gamepad"));

  /* Without a session the receiver stops talking; then drop every mirror. */
  nd_input_session(input, NULL, 0, 0);
  settle(input, 300);
  nd_input_mirror_clear(&mirror);
  nd_input_rules_free(&rules);
  close(tablet_mirror);
  close(buttons_mirror);
  close(keyboard_mirror);
  close(pen_mirror);
  destroy(pen);
  destroy(lid);
  destroy(tablet);
  destroy(buttons);
  destroy(secret);
  usleep(1200000);
}

int main(void) {
  if (getpid() != 1) {
    fputs("Use run-input-vm.sh; this test is VM-only.\n", stderr);
    return 2;
  }
  setbuf(stdout, NULL);
  setbuf(stderr, NULL);
  CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
  CHECK(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0);
  CHECK(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0);
  FILE *modules = fopen("/modules.list", "r");
  CHECK(modules);
  char path[256];
  while (fgets(path, sizeof(path), modules)) {
    path[strcspn(path, "\n")] = 0;
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(syscall(SYS_finit_module, fd, "", 0) == 0);
    close(fd);
  }
  fclose(modules);
  signal(SIGPIPE, SIG_IGN);
  signal(SIGUSR1, wakeup);
  int sockets[2];
  CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
  struct timeval timeout = {.tv_sec = 2};
  CHECK(setsockopt(sockets[0], SOL_SOCKET, SO_SNDTIMEO, &timeout,
                   sizeof(timeout)) == 0);
  /* This receiver's own rules, applied before anything is sent. */
  struct nd_input_rules local_rules = {0};
  device_rule(&local_rules, NULL, "NetDisplay test keyboard", BUS_USB, 0x4e44,
              10, "allow drop=LED_NUML");
  device_rule(&local_rules, NULL, "NetDisplay test secret", BUS_USB, 0x4e44, 12,
              "deny");
  device_rule(&local_rules, NULL, "NetDisplay test pen", BUS_USB, 0x056a,
              0x0374, "allow drop=ABS_TILT_X");
  device_rule(&local_rules, NULL, "NetDisplay test tablet mode", BUS_HOST,
              0x4e44, SW_TABLET_MODE + 20, "allow grab=0");
  struct nd_input_context input;
  CHECK(nd_input_start(&input, 1, &local_rules) == 0);
  struct nd_channel channel = {.fd = sockets[0]};
  nd_input_session(&input, &channel, 1, 0);
  usleep(200000);
  CHECK(atomic_load(&input.running));
  int keyboard = create_device(1);
  usleep(1200000);
  event(keyboard, EV_KEY, KEY_LEFTCTRL, 1);
  event(keyboard, EV_KEY, KEY_C, 1);
  CHECK(expect(sockets[1], EV_KEY, KEY_LEFTCTRL, 1, 2000));
  CHECK(expect(sockets[1], EV_KEY, KEY_C, 1, 2000));
  event(keyboard, EV_KEY, KEY_C, 0);
  event(keyboard, EV_KEY, KEY_LEFTCTRL, 0);
  CHECK(expect(sockets[1], EV_KEY, KEY_LEFTCTRL, 0, 2000));
  CHECK(!atomic_load(&input.quit));
  int mouse = create_device(0);
  usleep(1200000);
  event(mouse, EV_REL, REL_X, 7);
  CHECK(expect(sockets[1], EV_REL, REL_X, 7, 2000));
  event(mouse, EV_KEY, BTN_LEFT, 1);
  CHECK(expect(sockets[1], EV_KEY, BTN_LEFT, 1, 2000));
  CHECK(ioctl(mouse, UI_DEV_DESTROY) == 0);
  close(mouse);
  CHECK(expect(sockets[1], EV_KEY, BTN_LEFT, 0, 2000));
  event(keyboard, EV_KEY, KEY_A, 1);
  CHECK(expect(sockets[1], EV_KEY, KEY_A, 1, 2000));
  int second = create_device(1);
  usleep(1200000);
  event(second, EV_KEY, KEY_A, 1);
  CHECK(!expect(sockets[1], EV_KEY, KEY_A, 1, 200));
  CHECK(ioctl(keyboard, UI_DEV_DESTROY) == 0);
  close(keyboard);
  CHECK(!expect(sockets[1], EV_KEY, KEY_A, 0, 300));
  event(second, EV_KEY, KEY_A, 0);
  CHECK(expect(sockets[1], EV_KEY, KEY_A, 0, 2000));
  device_phase(&input, &channel, sockets, second);
  nd_input_session(&input, &channel, 1, 0);
  usleep(200000);
  nd_input_prompt(&input, 1);
  CHECK(input.paused);
  event(second, EV_KEY, KEY_C, 1);
  event(second, EV_KEY, KEY_C, 0);
  CHECK(!expect(sockets[1], EV_KEY, KEY_C, 1, 200));
  nd_input_prompt(&input, 0);
  usleep(200000);
  event(second, EV_KEY, KEY_ESC, 1);
  for (int i = 0; i < 8; i++)
    event(second, EV_KEY, KEY_ESC, 2);
  event(second, EV_KEY, KEY_ESC, 0);
  CHECK(expect(sockets[1], EV_KEY, KEY_ESC, 0, 2000));
  CHECK(!atomic_load(&input.quit));
  event(second, EV_KEY, KEY_C, 1);
  event(second, EV_KEY, KEY_C, 0);
  CHECK(expect(sockets[1], EV_KEY, KEY_C, 0, 2000));
  /* The local exit shortcut must work even when forwarding is disabled. */
  nd_input_session(&input, &channel, 0, 0);
  usleep(200000);
  for (int i = 0; i < 4; i++) {
    event(second, EV_KEY, KEY_ESC, 1);
    event(second, EV_KEY, KEY_ESC, 0);
  }
  usleep(200000);
  CHECK(!atomic_load(&input.quit));
  /* Reconnection must not erase four already completed local presses. */
  nd_input_session(&input, NULL, 0, 0);
  usleep(200000);
  event(second, EV_KEY, KEY_ESC, 1);
  event(second, EV_KEY, KEY_ESC, 0);
  for (int i = 0; i < 50 && atomic_load(&input.running); i++)
    usleep(100000);
  CHECK(atomic_load(&input.quit) && !atomic_load(&input.running));
  nd_input_session(&input, NULL, 0, 0);
  nd_input_stop(&input);
  nd_input_rules_free(&local_rules);
  close(second);
  close(sockets[0]);
  close(sockets[1]);
  finish(1);
}
