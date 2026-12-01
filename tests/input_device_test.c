// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include "common.h"
#include "input_device.h"
#include "input_mirror.h"

#define CHECK(x)                                                               \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "line %d: %s\n", __LINE__, #x);                          \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static const char RECEIVER[] = "11111111-2222-8333-8444-555555555555";
static const char DEVICE[] = "aaaaaaaa-bbbb-8ccc-8ddd-eeeeeeeeeeee";
static const char OTHER[] = "01234567-89ab-8cde-8f01-23456789abcd";

static void ids(void) {
  uint8_t a[NDC_UUID_SIZE], b[NDC_UUID_SIZE], c[NDC_UUID_SIZE];
  nd_input_device_uuid(a, BUS_USB, 0x045e, 0x0b12, 0x0509,
                       "Xbox Wireless Controller", "");
  nd_input_device_uuid(b, BUS_USB, 0x045e, 0x0b12, 0x0509,
                       "Xbox Wireless Controller", "");
  CHECK(!memcmp(a, b, sizeof(a)));
  nd_input_device_uuid(c, BUS_USB, 0x045e, 0x0b12, 0x0509,
                       "Xbox Wireless Controller", "3c:fa:06:00:00:01");
  CHECK(memcmp(a, c, sizeof(a)));
  nd_input_device_uuid(c, BUS_BLUETOOTH, 0x045e, 0x0b12, 0x0509,
                       "Xbox Wireless Controller", "");
  CHECK(memcmp(a, c, sizeof(a)));
  CHECK((a[6] >> 4) == 8 && (a[8] >> 6) == 2);
  char text[ND_UUID_TEXT];
  nd_uuid_format(text, a);
  CHECK(strlen(text) == 36 && text[14] == '8');
  CHECK(nd_uuid_parse(b, text) == 0 && !memcmp(a, b, sizeof(a)));
  CHECK(nd_uuid_parse(b, "AAAAAAAA-BBBB-8CCC-8DDD-EEEEEEEEEEEE") == 0);
  CHECK(nd_uuid_parse(b, "aaaaaaaa-bbbb-8ccc-8ddd-eeeeeeeeeee") < 0);
  CHECK(nd_uuid_parse(b, "aaaaaaaaxbbbb-8ccc-8ddd-eeeeeeeeeeee") < 0);
  CHECK(nd_uuid_parse(b, "gaaaaaaa-bbbb-8ccc-8ddd-eeeeeeeeeeee") < 0);
  if (nd_input_receiver_uuid(a) == 0) {
    CHECK(nd_input_receiver_uuid(b) == 0 && !memcmp(a, b, sizeof(a)));
    CHECK((a[6] >> 4) == 8);
  }
}

static void effects(void) {
  struct ff_effect in, out;
  struct ndc_input_effect wire;
  memset(&in, 0, sizeof(in));
  in.type = FF_RUMBLE;
  in.id = 3;
  in.replay.length = 500;
  in.u.rumble.strong_magnitude = 0xc000;
  in.u.rumble.weak_magnitude = 0x4000;
  nd_input_effect_encode(&wire, 7, &in);
  CHECK(ntohs(wire.handle) == 7);
  CHECK(nd_input_effect_decode(&out, &wire) == 0);
  CHECK(out.type == FF_RUMBLE && out.id == 3 && out.replay.length == 500 &&
        out.u.rumble.strong_magnitude == 0xc000 &&
        out.u.rumble.weak_magnitude == 0x4000);

  memset(&in, 0, sizeof(in));
  in.type = FF_PERIODIC;
  in.direction = 0x4000;
  in.u.periodic.waveform = FF_SINE;
  in.u.periodic.period = 100;
  in.u.periodic.magnitude = -2000;
  in.u.periodic.envelope.fade_level = 9;
  in.u.periodic.custom_len = 5;
  nd_input_effect_encode(&wire, 1, &in);
  CHECK(nd_input_effect_decode(&out, &wire) == 0);
  CHECK(out.direction == 0x4000 && out.u.periodic.waveform == FF_SINE &&
        out.u.periodic.period == 100 && out.u.periodic.magnitude == -2000 &&
        out.u.periodic.envelope.fade_level == 9 && !out.u.periodic.custom_len &&
        !out.u.periodic.custom_data);

  memset(&in, 0, sizeof(in));
  in.type = FF_SPRING;
  in.u.condition[1].center = -77;
  in.u.condition[1].deadband = 12;
  nd_input_effect_encode(&wire, 1, &in);
  CHECK(nd_input_effect_decode(&out, &wire) == 0);
  CHECK(out.u.condition[1].center == -77 && out.u.condition[1].deadband == 12);

  in.type = FF_PERIODIC;
  memset(&in.u, 0, sizeof(in.u));
  in.u.periodic.waveform = FF_CUSTOM;
  nd_input_effect_encode(&wire, 1, &in);
  CHECK(nd_input_effect_decode(&out, &wire) < 0);
  wire.type = htons(0x7f);
  CHECK(nd_input_effect_decode(&out, &wire) < 0);
}

static void names(void) {
  uint16_t type, code;
  CHECK(nd_input_name_lookup("KEY_SLEEP", &type, &code) == 0 &&
        type == EV_KEY && code == KEY_SLEEP);
  CHECK(nd_input_name_lookup("BTN_SOUTH", &type, &code) == 0 &&
        type == EV_KEY && code == BTN_SOUTH);
  CHECK(nd_input_name_lookup("SW_LID", &type, &code) == 0 && type == EV_SW &&
        code == SW_LID);
  CHECK(nd_input_name_lookup("ABS_MT_SLOT", &type, &code) == 0 &&
        type == EV_ABS && code == ABS_MT_SLOT);
  CHECK(nd_input_name_lookup("EV_SW", &type, &code) == 0 && type == EV_SW &&
        code == 0xffff);
  CHECK(nd_input_name_lookup("KEY_NOPE", &type, &code) < 0);
  CHECK(nd_input_name_lookup("KEY_MAX", &type, &code) < 0);
}

static void rules(void) {
  struct nd_input_rules r = {0};
  char error[160], rule[256];
  uint8_t receiver[NDC_UUID_SIZE], device[NDC_UUID_SIZE], other[NDC_UUID_SIZE];
  CHECK(nd_uuid_parse(receiver, RECEIVER) == 0);
  CHECK(nd_uuid_parse(device, DEVICE) == 0);
  CHECK(nd_uuid_parse(other, OTHER) == 0);
  CHECK(!nd_input_rule_match(&r, receiver, device));

  const char *bad[] = {"*",
                       "* maybe",
                       "bogus allow",
                       "*/bogus allow",
                       "* allow drop=KEY_NOPE",
                       "* allow drop=EV_SYN",
                       "* allow drop=FF_RUMBLE",
                       "* allow grab=2",
                       "* allow loud"};
  for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
    CHECK(nd_input_rule_parse(&r, bad[i], error, sizeof(error)) < 0 &&
          error[0]);
  CHECK(r.count == 0);

  CHECK(nd_input_rule_parse(&r, "* allow drop=KEY_SLEEP,SW_LID,EV_FF", error,
                            sizeof(error)) == 0);
  snprintf(rule, sizeof(rule), "%s deny", DEVICE);
  CHECK(nd_input_rule_parse(&r, rule, error, sizeof(error)) == 0);
  snprintf(rule, sizeof(rule), "%s/* allow grab=0", RECEIVER);
  CHECK(nd_input_rule_parse(&r, rule, error, sizeof(error)) == 0);
  snprintf(rule, sizeof(rule), "%s/%s  allow\tdrop=KEY_A", RECEIVER, OTHER);
  CHECK(nd_input_rule_parse(&r, rule, error, sizeof(error)) == 0);
  CHECK(r.count == 4);

  const struct nd_input_rule *all = &r.rules[0];
  CHECK(nd_bit_test(all->drop_key, KEY_SLEEP) &&
        !nd_bit_test(all->drop_key, KEY_A));
  CHECK(nd_bit_test(all->drop_sw, SW_LID) && (all->drop_types >> EV_FF & 1));

  /* A device id beats a receiver id, both beat neither. */
  CHECK(nd_input_rule_match(&r, receiver, device) == &r.rules[1]);
  CHECK(nd_input_rule_match(&r, other, device) == &r.rules[1]);
  CHECK(nd_input_rule_match(&r, receiver, other) == &r.rules[3]);
  CHECK(nd_input_rule_match(&r, receiver, receiver) == &r.rules[2]);
  CHECK(r.rules[2].no_grab && !r.rules[1].no_grab);
  CHECK(nd_input_rule_match(&r, other, other) == &r.rules[0]);
  /* The last of equally specific rules wins. */
  CHECK(nd_input_rule_parse(&r, "*/* allow", error, sizeof(error)) == 0);
  CHECK(nd_input_rule_match(&r, other, other) == &r.rules[4]);
  nd_input_rules_free(&r);
  CHECK(!r.rules && !r.count);
}

/* What a receiver's rule drops never reaches the source. */
static void strip(void) {
  struct nd_input_rules r = {0};
  char error[160];
  CHECK(nd_input_rule_parse(&r,
                            "* allow drop=KEY_SLEEP,ABS_TILT_X,LED_NUML,EV_SW,"
                            "EV_FF",
                            error, sizeof(error)) == 0);
  struct ndc_input_device d, before;
  memset(&d, 0, sizeof(d));
  const uint16_t types[] = {EV_KEY, EV_REP, EV_ABS, EV_SW, EV_LED, EV_FF};
  for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); i++)
    nd_bit_set(d.ev, types[i]);
  nd_bit_set(d.key, KEY_A);
  nd_bit_set(d.key, KEY_SLEEP);
  nd_bit_set(d.abs, ABS_X);
  nd_bit_set(d.abs, ABS_TILT_X);
  d.axis_count = 2;
  nd_bit_set(d.sw, SW_LID);
  nd_bit_set(d.sw_state, SW_LID);
  nd_bit_set(d.led, LED_CAPSL);
  nd_bit_set(d.led, LED_NUML);
  nd_bit_set(d.ff, FF_RUMBLE);
  d.ff_effects = htons(16);
  before = d;
  CHECK(nd_input_device_strip(&d, NULL) == 1 &&
        !memcmp(&d, &before, sizeof(d)));

  CHECK(nd_input_device_strip(&d, &r.rules[0]) == 1);
  CHECK(nd_bit_test(d.key, KEY_A) && !nd_bit_test(d.key, KEY_SLEEP) &&
        nd_bit_test(d.ev, EV_REP));
  CHECK(d.axis_count == 1 && nd_bit_test(d.abs, ABS_X) &&
        !nd_bit_test(d.abs, ABS_TILT_X));
  CHECK(!nd_bit_test(d.ev, EV_SW) && !nd_bit_test(d.sw, SW_LID) &&
        !nd_bit_test(d.sw_state, SW_LID));
  CHECK(nd_bit_test(d.led, LED_CAPSL) && !nd_bit_test(d.led, LED_NUML));
  CHECK(!nd_bit_test(d.ev, EV_FF) && !nd_bit_test(d.ff, FF_RUMBLE) &&
        !d.ff_effects);
  CHECK(nd_input_rule_drops(&r.rules[0], EV_SW, SW_TABLET_MODE) &&
        nd_input_rule_drops(&r.rules[0], EV_SW, 0xffff) &&
        !nd_input_rule_drops(&r.rules[0], EV_KEY, 0xffff) &&
        !nd_input_rule_drops(NULL, EV_KEY, KEY_SLEEP));

  /* A sleep button has nothing left, so it stays on the receiver. */
  memset(&d, 0, sizeof(d));
  nd_bit_set(d.ev, EV_KEY);
  nd_bit_set(d.ev, EV_REP);
  nd_bit_set(d.key, KEY_SLEEP);
  CHECK(nd_input_device_strip(&d, &r.rules[0]) == 0 &&
        !nd_bit_test(d.ev, EV_KEY) && !nd_bit_test(d.ev, EV_REP));
  nd_input_rules_free(&r);
}

/* Every input_device= line shipped in an example config must parse. */
static void example_rules(const char *path) {
  FILE *f = fopen(path, "r");
  CHECK(f);
  struct nd_input_rules r = {0};
  char line[4096], error[160];
  while (fgets(line, sizeof(line), f)) {
    line[strcspn(line, "\n")] = 0;
    if (strncmp(line, "input_device=", 13))
      continue;
    if (nd_input_rule_parse(&r, line + 13, error, sizeof(error)) < 0) {
      fprintf(stderr, "%s: %s\n", path, error);
      exit(1);
    }
  }
  fclose(f);
  CHECK(r.count >= 1);
  nd_input_rules_free(&r);
}

int main(int argc, char **argv) {
  ids();
  effects();
  names();
  rules();
  strip();
  for (int i = 1; i < argc; i++)
    example_rules(argv[i]);
  puts("input device ids, effects, names, rules and stripping passed");
  return 0;
}
