// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "common.h"
#include "input_receiver.h"
#include "touch_input.h"
#include <poll.h>

#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #x, strerror(errno));    \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)
#define LONG_BITS (sizeof(unsigned long) * 8u)
static int hotkeys(const unsigned *codes, size_t count) {
  unsigned long bits[(KEY_CNT + LONG_BITS - 1) / LONG_BITS] = {0};
  for (size_t i = 0; i < count; i++)
    bits[codes[i] / LONG_BITS] |= 1ul << (codes[i] % LONG_BITS);
  return nd_input_hotkey_device(bits);
}
#define HOTKEYS(...)                                                           \
  hotkeys((const unsigned[]){__VA_ARGS__},                                     \
          sizeof((const unsigned[]){__VA_ARGS__}) / sizeof(unsigned))

int main(void) {
  /* Key sets reported by real laptop and keyboard side devices. */
  CHECK(HOTKEYS(KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, KEY_SWITCHVIDEOMODE,
                KEY_VIDEO_NEXT, KEY_VIDEO_PREV, KEY_BRIGHTNESS_CYCLE,
                KEY_BRIGHTNESS_AUTO, KEY_DISPLAY_OFF)); /* Video Bus */
  CHECK(HOTKEYS(KEY_SLEEP, KEY_SUSPEND, KEY_WLAN, KEY_BLUETOOTH, KEY_F20,
                KEY_MUTE, KEY_BRIGHTNESSUP)); /* ThinkPad Extra Buttons */
  CHECK(HOTKEYS(BTN_0, KEY_POWER, KEY_MUTE, KEY_VOLUMEUP)); /* Consumer */
  CHECK(!HOTKEYS(KEY_POWER));                         /* Power Button */
  CHECK(!HOTKEYS(KEY_SLEEP));                         /* Sleep Button */
  CHECK(!HOTKEYS(KEY_POWER, KEY_SLEEP, KEY_WAKEUP));  /* System Control */
  CHECK(!HOTKEYS(KEY_RFKILL));                        /* Wireless hotkeys */
  CHECK(!HOTKEYS(BTN_LEFT, BTN_RIGHT));               /* buttons only */
  CHECK(!HOTKEYS(BTN_SOUTH, BTN_MODE, KEY_RECORD));   /* gamepad */
  CHECK(!HOTKEYS(BTN_TOOL_PEN, BTN_STYLUS, KEY_PROG1)); /* tablet */
  CHECK(!HOTKEYS(BTN_TRIGGER_HAPPY1, KEY_VOLUMEUP));
  CHECK(nd_input_local_key(KEY_POWER) && nd_input_local_key(KEY_SLEEP) &&
        nd_input_local_key(KEY_WLAN) && nd_input_local_key(KEY_RFKILL));
  CHECK(!nd_input_local_key(KEY_BRIGHTNESSUP) && !nd_input_local_key(KEY_MUTE) &&
        !nd_input_local_key(KEY_F20) && !nd_input_local_key(KEY_A));

  CHECK(nd_touch_event_valid(EV_ABS, ABS_MT_SLOT, 9));
  CHECK(!nd_touch_event_valid(EV_ABS, ABS_MT_SLOT, 10));
  CHECK(nd_touch_event_valid(EV_ABS, ABS_MT_TRACKING_ID, -1));
  CHECK(!nd_touch_event_valid(EV_ABS, ABS_MT_TRACKING_ID, -2));
  CHECK(nd_touch_event_valid(EV_ABS, ABS_MT_POSITION_X, 65535));
  CHECK(!nd_touch_event_valid(EV_ABS, ABS_MT_POSITION_Y, 65536));
  CHECK(!nd_touch_event_valid(EV_ABS, ABS_MT_PRESSURE, 256));
  CHECK(nd_touch_event_valid(EV_KEY, BTN_TOUCH, 0));
  CHECK(!nd_touch_event_valid(EV_KEY, KEY_ENTER, 1));
  CHECK(!nd_touch_event_valid(EV_REL, REL_X, 1));
  CHECK(nd_touch_event_valid(EV_SYN, SYN_REPORT, 0));
  CHECK(!nd_touch_event_valid(EV_SYN, SYN_DROPPED, 0));
  struct nd_input_state state = {0};
  struct nd_input_keys keyboard = {0}, second = {0}, mouse = {0};
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_LEFTCTRL, 1) == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_C, 1) == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_C, 0) == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_LEFTCTRL, 0) == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 1) == 1);
  for (int i = 0; i < 10; i++)
    CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 2) == 0);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 1) == 0);
  CHECK(state.escape_count == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 0) == 1);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_A, 1) == 1 &&
        state.escape_count == 0);
  CHECK(nd_input_key(&state, &second, NDC_DEV_KBM, 1, KEY_A, 1) == 0);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_A, 0) == 0);
  CHECK(nd_input_key(&state, &second, NDC_DEV_KBM, 1, KEY_A, 0) == 1);
  CHECK(nd_input_key(&state, &second, NDC_DEV_KBM, 1, KEY_A, 0) == 0);
  for (int i = 0; i < 4; i++) {
    CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 1) == 1);
    CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 0) == 1);
  }
  CHECK(nd_input_key(&state, &mouse, NDC_DEV_KBM, 0, BTN_LEFT, 1) == 1);
  CHECK(nd_input_key(&state, &mouse, NDC_DEV_KBM, 0, BTN_LEFT, 0) == 1 &&
        state.escape_count == 4);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_ESC, 1) == 2);
  CHECK(nd_input_key(&state, &keyboard, NDC_DEV_KBM, 1, KEY_CNT, 1) == 0);

  int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
  CHECK(master >= 0);
  CHECK(grantpt(master) == 0 && unlockpt(master) == 0);
  int slave = open(ptsname(master), O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
  CHECK(slave >= 0);
  struct termios before, during, after;
  CHECK(tcgetattr(slave, &before) == 0);
  struct nd_input_terminal terminal = {.fd = slave};
  CHECK(nd_input_terminal_enter(&terminal, slave) == 0);
  CHECK(tcgetattr(slave, &during) == 0);
  CHECK(!(during.c_lflag & (ISIG | ICANON | ECHO)));
  CHECK(during.c_oflag == before.c_oflag);
  const char control[] = {3, 27};
  CHECK(write(master, control, sizeof(control)) == sizeof(control));
  struct pollfd p = {.fd = slave, .events = POLLIN};
  CHECK(poll(&p, 1, 1000) == 1);
  char got[2];
  CHECK(read(slave, got, sizeof(got)) == sizeof(got));
  CHECK(!memcmp(got, control, sizeof(got)));
  nd_input_terminal_restore(&terminal);
  CHECK(tcgetattr(slave, &after) == 0);
  CHECK(after.c_iflag == before.c_iflag && after.c_oflag == before.c_oflag &&
        after.c_lflag == before.c_lflag && after.c_cflag == before.c_cflag);
  CHECK(!memcmp(after.c_cc, before.c_cc, sizeof(before.c_cc)));
  nd_input_terminal_restore(&terminal);
  close(slave);
  close(master);
  puts("hotkey devices, raw Ctrl+C, terminal restoration, Escape presses and "
       "shared key lifetimes passed");
  return 0;
}
