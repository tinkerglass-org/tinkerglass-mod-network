// The settings check shared by the panel and `tg network`: it must refuse what the network program
// refuses (src/net_config.c) and nothing it takes.
import assert from "node:assert/strict";
import { test } from "node:test";
import { bandChannels, CHANNELS_5G, DEFAULTS, FALLBACK_COUNTRY, fromConfig, invalid, problems, pskState, toConfig } from "../web/settings.ts";

test("the name is 1 to 32 bytes of UTF-8, not characters", () => {
  assert.equal(invalid("ssid", "a".repeat(32)), null);
  assert.match(invalid("ssid", "a".repeat(33))!, /1 to 32 bytes \(this is 33\)/);
  assert.equal(invalid("ssid", "é".repeat(16)), null);                // 32 bytes
  assert.match(invalid("ssid", `${"é".repeat(16)}a`)!, /this is 33/);  // 17 characters, 33 bytes
  assert.match(invalid("ssid", "日本語".repeat(4))!, /this is 36/);
  assert.match(invalid("ap_ssid", "")!, /1 to 32 bytes/);
  assert.equal(invalid("ssid", ""), null);
  assert.equal(invalid("ssid", "my net 5G"), null);
});

test("names and passwords with quotes, backslashes or control characters are refused", () => {
  for (const bad of ['a"b', "a\\b", "a\nb", "a\tb", "a\x7fb", "a\x00b"]) {
    assert.match(invalid("ssid", bad)!, /quotes, backslashes or control/, JSON.stringify(bad));
    assert.match(invalid("psk", `${bad}cdefgh`)!, /quotes, backslashes, control/, JSON.stringify(bad));
  }
  assert.equal(invalid("ssid", "it's"), null);
  assert.equal(invalid("psk", "it's fine!"), null);
});

test("a password is empty (open) or 8 to 63 printable ASCII characters", () => {
  assert.equal(invalid("psk", ""), null);
  assert.match(invalid("psk", "a".repeat(7))!, /8 to 63 characters \(this is 7\)/);
  assert.equal(invalid("psk", "a".repeat(8)), null);
  assert.equal(invalid("psk", "a".repeat(63)), null);
  assert.match(invalid("psk", "a".repeat(64))!, /this is 64/);
  assert.match(invalid("psk", "pässwört")!, /non-ASCII/);
});

test("the hotspot channel is 0 (automatic, the default) to 13, channel_5g off or 36 to 48; the mode hotspot or join", () => {
  assert.equal(DEFAULTS.channel, 0);
  for (const ok of ["0", "1", "6", "13"]) assert.equal(invalid("channel", ok), null, ok);
  for (const bad of ["-1", "14", "36", "6.5", ""]) assert.match(invalid("channel", bad)!, /must be 0 to 13/, bad);
  assert.deepEqual([CHANNELS_5G, DEFAULTS.channel_5g, DEFAULTS.hotspot_5g], [["36", "40", "44", "48"], "36", false]);
  for (const ok of CHANNELS_5G) assert.equal(invalid("channel_5g", ok), null, ok);
  for (const bad of ["52", "149", "6", ""]) assert.match(invalid("channel_5g", bad)!, /must be 36, 40, 44, 48/, bad);
  assert.match(invalid("mode", "ap")!, /must be hotspot or join/, "ap was the stored name of the hotspot");
  assert.equal(invalid("mode", "hotspot"), null);
  assert.match(invalid("mode", "off")!, /must be hotspot or join/, "the switch on its page is the only on/off");
  assert.equal(invalid("mode", "join"), null);
});

test("band and hotspot country", () => {
  assert.deepEqual([DEFAULTS.band, DEFAULTS.country], ["24", FALLBACK_COUNTRY]);
  assert.equal(fromConfig({country: ""}).country, FALLBACK_COUNTRY);
  for (const b of ["both", "auto", "5low", "5", "24"]) assert.equal(invalid("band", b), null, b);
  assert.match(invalid("band", "5.8")!, /must be both, 5low, 5, 24/);
  for (const ok of ["DE", ""]) assert.equal(invalid("country", ok), null);
  for (const bad of ["de", "D", "DEU", "ZZ", "EU"]) assert.match(invalid("country", bad)!, /two-letter country code in capitals/, bad);
  assert.deepEqual(bandChannels("5low"), [36, 40, 44, 48]);
  assert.equal(bandChannels("5")!.length, 19);
  assert.ok(bandChannels("5")!.every((c) => 5000 + 5 * c + 10 <= 5725));
  assert.equal(bandChannels("both"), null);
});

test("the join band does not restrict the hotspot and leaving country empty is valid", () => {
  const ap = { mode: "hotspot" as const, channel: 6, channel_5g: "36", country: "US" };
  assert.deepEqual(problems({ ...ap, band: "5low" }), {});
  assert.deepEqual(problems({ ...ap, channel_5g: "36", band: "24" }), {});
  assert.deepEqual(problems({ ...ap, channel_5g: "36", band: "5low" }), {});
  assert.deepEqual(problems({ ...ap, channel_5g: "48", band: "5" }), {});
  assert.deepEqual(problems({ ...ap, mode: "join", band: "5low" }), {});
  assert.deepEqual(problems({ ...ap, channel_5g: "36", band: "5low", country: "" }), {});
  assert.deepEqual(problems({ ...ap, band: "24", country: "" }), {});
});

test("stored values read as the program reads them", () => {
  assert.deepEqual(fromConfig({}), DEFAULTS);
  assert.deepEqual(fromConfig({ mode: "join", ssid: "home", psk: "", channel: "20", channel_5g: "44", band: "5low", country: "JP" }),
    { mode: "join", ssid: "home", psk: "", ap_ssid: DEFAULTS.ap_ssid, ap_psk: DEFAULTS.ap_psk, hotspot_5g: false, channel: 13, channel_5g: "44", band: "5low", country: "JP", hostname: DEFAULTS.hostname });
  assert.equal(fromConfig({ mode: "mesh" }).mode, "hotspot");
  assert.equal(fromConfig({ mode: "ap" }).mode, "hotspot", "ap was the stored name of the hotspot");
  assert.equal(fromConfig({ mode: "off" }).mode, "hotspot", "off was a mode until 0.3.0");
  assert.equal(fromConfig({ band: "auto" }).band, "both", "auto was the name of both");
  assert.equal(fromConfig({ channel: "x" }).channel, DEFAULTS.channel);
  assert.equal(fromConfig({ channel: "11" }).channel, 11);
  assert.deepEqual([fromConfig({ channel_5g: "52" }).channel_5g, fromConfig({ band: "x" }).band, fromConfig({ country: "jp" }).country], ["36", "24", "jp"]);
  assert.equal(fromConfig({channel_5g: "36"}).hotspot_5g, false);
  for (const on of ["1", "true", "on"]) assert.equal(fromConfig({channel_5g: "off", hotspot_5g: on}).hotspot_5g, true, on);
  for (const off of ["0", "false", "off", "yes", ""]) assert.equal(fromConfig({hotspot_5g: off}).hotspot_5g, false, off);
  assert.deepEqual(toConfig({ mode: "hotspot", channel: 11 }), { mode: "hotspot", channel: "11" });
  assert.deepEqual(problems({ ...DEFAULTS, psk: "short", channel: 14 }), { psk: invalid("psk", "short"), channel: invalid("channel", "14") });
  // an empty join name is fine while join is not the mode; the program refuses to join without one
  assert.deepEqual(problems({ ...DEFAULTS, ssid: "" }), {});
  assert.deepEqual(problems({ ...DEFAULTS, mode: "join", ssid: "" }), { ssid: "is needed to join a network" });
});

test("the mDNS name is a DNS label, empty announces nothing, and a stored bad one reads as the default", () => {
  assert.equal(DEFAULTS.hostname, "auto");
  for (const ok of ["auto", "tinkerglass", "Goggles-3", "a", "3d", "a".repeat(63), ""]) assert.equal(invalid("hostname", ok), null, ok);
  for (const bad of ["-a", "a-", "a b", "a.b", "a_b", "é", "a\n", "a".repeat(64)]) assert.match(invalid("hostname", bad)!, /letters, digits or hyphens/, JSON.stringify(bad));
  assert.equal(fromConfig({ hostname: "goggles" }).hostname, "goggles");
  assert.equal(fromConfig({ hostname: "" }).hostname, "", "present and empty: none, as the program reads it");
  assert.equal(fromConfig({ hostname: "not a name" }).hostname, DEFAULTS.hostname);
  assert.deepEqual(problems({ ...DEFAULTS, hostname: "-x" }), { hostname: invalid("hostname", "-x") });
});

test("the password state", () => {
  assert.equal(pskState(DEFAULTS.ap_psk), "default");
  assert.equal(pskState(""), "open");
  assert.equal(pskState("correct horse"), "set");
});
