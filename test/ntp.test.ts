// `network ntp` (src/net_ntp.c) against a local NTP server and a stand-in for core.hub's clock program.
import assert from "node:assert/strict";
import { type ChildProcess, execFileSync, spawn, spawnSync } from "node:child_process";
import { createSocket } from "node:dgram";
import { once } from "node:events";
import { existsSync, mkdirSync, readdirSync, readFileSync, symlinkSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { linuxC } from "../../../host/testing.ts";
import { tmpDir } from "../../../host/leftovers.ts";
import contract from "../contract.json" with { type: "json" };
import manifest from "../mod.json" with { type: "json" };

const { after, before, test } = linuxC;
const HERE = dirname(fileURLToPath(import.meta.url)), SRC = resolve(HERE, "../src");
const TMP = tmpDir("ntp-"), CLI = join(TMP, "network"), HUB = join(TMP, "hub");
let holder: ChildProcess, started: string;

after(() => void holder?.kill());

before(() => {
  // TG_HOST: tg_clock.h then runs $TG_TEST_HUB
  execFileSync("cc", ["-O1", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-DTG_WIFI_HOST_TEST", "-DTG_HOST", "-I", resolve(HERE, "../../../device/sdk"),
    "-I", resolve(HERE, "../gen"), "-I", SRC, "-o", CLI, ...readdirSync(SRC).filter((f) => f.endsWith(".c")).map((f) => join(SRC, f))]);
  // the link's holder: the program looks for a live process of this name
  mkdirSync(join(TMP, "holder"));
  execFileSync("cc", ["-x", "c", "-o", join(TMP, "holder/network"), "-"], { input: "#include <unistd.h>\nint main(void) { pause(); }\n" });
  holder = spawn(join(TMP, "holder/network"), { stdio: "ignore" });
  started = readFileSync(`/proc/${holder.pid}/stat`, "utf8").split(") ")[1].split(" ")[19];
  writeFileSync(HUB, '#!/bin/sh\necho "$*" >> "$TG_TEST_CALLS"\nexit "${TG_TEST_HUB_EXIT:-0}"\n', { mode: 0o755 });
});

interface Reply { first?: number; stratum?: number; echo?: boolean; atMs?: number; length?: number; otherPort?: boolean; silent?: boolean; noTime?: boolean }

function stamp(b: Buffer, at: number, ms: number) {
  b.writeUInt32BE((Math.floor(ms / 1000) + 2208988800) % 2 ** 32, at);
  b.writeUInt32BE(Math.floor(((ms % 1000) / 1000) * 2 ** 32), at + 4);
}

const uptime = () => Math.round(Number(readFileSync("/proc/uptime", "utf8").split(" ")[0]) * 1000);
let seq = 0;

/** `network ntp` on a joined link, against a server that answers as `reply` says. */
async function ntp(reply: Reply = {}, o: { mode?: string; lease?: string; hubExit?: number; pressed?: boolean; before?: string; during?: string; routeStays?: boolean; interrupt?: boolean; twice?: boolean; lockIsLink?: boolean } = {}) {
  const root = join(TMP, `r${seq++}`), run = join(root, "run"), calls = join(root, "calls"), log = join(root, "commands");
  mkdirSync(run, { recursive: true });
  if (o.mode !== "") writeFileSync(join(run, contract.network.state_file), `state=up\nlink=wifi\nmode=${o.mode ?? "join"}\npid=${holder.pid}\nstart=${started}\ninterface=wlan0\naddress=192.168.1.50\nssid=home\nsince=1\n`);
  writeFileSync(join(run, "dhcp.lease"), o.lease ?? "wlan0 192.168.1.50 3600 1 192.168.1.1\n");
  if (o.before) writeFileSync(join(run, "status"), o.before);
  if (o.lockIsLink) symlinkSync(join(root, "elsewhere"), join(run, "ntp.lock"));
  if (o.routeStays) {     // `ip` answers the first time, not the second
    mkdirSync(join(root, "dry/ip.then"), { recursive: true });
    writeFileSync(join(root, "dry/ip.then/ip.exit"), "2");
  }
  const server = createSocket("udp4"), other = createSocket("udp4");
  await Promise.all([server, other].map((s) => new Promise<void>((r) => s.bind(0, "127.0.0.1", r))));
  let asked = 0;
  server.on("message", (req, from) => {
    asked++;
    if (o.interrupt) child.kill("SIGINT");
    if (reply.silent) return;
    const b = Buffer.alloc(48), now = reply.atMs ?? Date.now();
    b[0] = reply.first ?? 0x24;
    b[1] = reply.stratum ?? 3;
    if (reply.echo !== false) req.copy(b, 24, 40, 48);
    stamp(b, 32, now);
    if (!reply.noTime) stamp(b, 40, now);
    (reply.otherPort ? other : server).send(b.subarray(0, reply.length ?? 48), from.port, from.address);
  });
  const child = spawn(CLI, ["ntp"], { stdio: ["ignore", "ignore", "pipe"], env: { PATH: process.env.PATH, TG_WIFI_ROOT: root, TG_RUN_DIR: run, TG_WIFI_DRY_RUN: log,
    TG_CONFIG_FILE: join(root, "none.conf"), TG_TEST_NTP_PORT: String(server.address().port), TG_TEST_HUB: HUB, TG_TEST_CALLS: calls, TG_TEST_HUB_EXIT: String(o.hubExit ?? 0), ...(o.pressed && { TG_LAUNCHED_BY: "menu" }) } });
  let card = "";
  const status = join(run, "status");
  const look = setInterval(() => {
    const now = existsSync(status) ? readFileSync(status, "utf8") : "";
    if (card || !now || now === o.before) return;
    card = now;
    if (o.during) writeFileSync(status, o.during);
  }, 50);
  let second = "";
  if (o.twice) {
    while (!card) await new Promise((r) => setTimeout(r, 20));
    second = spawnSync(CLI, ["ntp"], { env: { PATH: process.env.PATH, TG_WIFI_ROOT: root, TG_RUN_DIR: run, TG_LAUNCHED_BY: "menu" }, encoding: "utf8" }).stderr;
  }
  let said = "";
  child.stderr.on("data", (d) => (said += d));
  const [code] = await once(child, "close");
  clearInterval(look);
  for (const s of [server, other]) s.close();
  const read = (p: string) => (existsSync(p) ? readFileSync(p, "utf8").trim().split("\n") : []);
  return { code, second, said: said.trim(), calls: read(calls), commands: read(log), asked, card, left: existsSync(status) ? readFileSync(status, "utf8") : "" };
}

test("the time goes to the platform's program with the moment it was right and no zone; the route lasts as long as the question", async () => {
  const r = await ntp();
  assert.deepEqual([r.code, r.said], [0, "network: clock set from the internet"]);
  const m = /^--set-clock (\d+) keep (\d+)$/.exec(r.calls.join("\n"));
  assert.ok(m, r.calls.join("\n"));
  const off = Number(m[1]) - Number(m[2]) - (Date.now() - uptime());
  assert.ok(Math.abs(off) < 100, `${off} ms off`);
  const [server] = contract.ntp.servers;
  assert.deepEqual(r.commands, ["replace", "del"].map((what) => `/system/bin/ip route ${what} ${server}/32 via 192.168.1.1 dev wlan0`));
});

test("a reply that is no answer to this request, or has no usable time, sets nothing; every server is asked and no route stays", async () => {
  for (const [reply, why] of [
    [{ echo: false }, /not for this request/], [{ length: 47 }, /not an NTP reply/], [{ first: 0x23 }, /not an NTP reply/], [{ stratum: 0 }, /no time to give/],
    [{ stratum: 16 }, /no time to give/], [{ first: 0xe4 }, /no time to give/], [{ noTime: true }, /no time to give/], [{ atMs: Date.UTC(2020, 5, 1) }, /time is wrong/], [{ atMs: Date.UTC(2099, 0, 1) }, /time is wrong/],
  ] as [Reply, RegExp][]) {
    const r = await ntp(reply);
    assert.equal(r.code, 1, String(why));
    assert.match(r.said, why);
    assert.deepEqual([r.calls, r.asked], [[], contract.ntp.servers.length]);
    assert.deepEqual(r.commands.map((c) => c.split(" ")[2]), contract.ntp.servers.flatMap(() => ["replace", "del"]));
  }
});

test("after NTP's seconds start again in 2036 the date is still right", async () => {
  const wanted = Date.UTC(2040, 0, 1), r = await ntp({ atMs: wanted });
  assert.equal(r.code, 0, r.said);
  assert.ok(Math.abs(Number(r.calls[0].split(" ")[1]) - wanted) < 100, r.calls[0]);
});

test("no answer, or one from another port", async () => {
  for (const reply of [{ silent: true }, { otherPort: true }]) {
    const r = await ntp(reply);
    assert.deepEqual([r.code, r.calls], [1, []]);
    assert.match(r.said, /^network: clock not set: no time from the internet \(no answer\)$/);
  }
});

test("without a joined network, or a router in it, nothing is asked", async () => {
  for (const o of [{ mode: "" }, { mode: "hotspot" },
    { lease: "wlan0 192.168.1.50 3600 1 -\n" }, { lease: "wlan0 192.168.1.50 3600 1\n" }, { lease: "wlan1 10.0.0.5 3600 1 10.0.0.1\n" }]) {
    const r = await ntp({}, o);
    assert.equal(r.code, 1);
    assert.match(r.said, "lease" in o ? /has no router$/ : /join a network first/);
    assert.deepEqual([r.asked, r.calls, r.commands], [0, [], []]);
  }
});

test("what the platform's program answers is passed on", async () => {
  const r = await ntp({}, { hubExit: 6 });
  assert.equal(r.code, 1);
  assert.match(r.said, /^network: clock not set: the goggles are busy; nothing was sent$/);
});

test("a time that was sent but not confirmed is not called unset", async () => {
  const r = await ntp({}, { hubExit: 4, pressed: true });
  assert.equal(r.code, 1);
  assert.match(r.said, /^network: clock not confirmed: no confirmation; the time may be set$/);
  assert.match(r.card, /\ntone=amber\nvalue=Check the clock\n/);
});

test("a card that says why no link came up is there again after the answer, and a newer one stays", async () => {
  const before = "tone=red\nvalue=Not connected\ndetail=wrong password\n", during = "tone=red\nvalue=Could not start\ndetail=newer\n";
  const [kept, newer] = await Promise.all([ntp({}, { pressed: true, mode: "", before }), ntp({}, { pressed: true, mode: "", before, during })]);
  for (const r of [kept, newer]) assert.match(r.card, /\nvalue=Clock not set\n/);
  assert.deepEqual([kept.left, newer.left], [before, during]);
});

test("a second press while the first one's answer shows does nothing", async () => {
  const before = "tone=red\nvalue=Not connected\ndetail=wrong password\n";
  const r = await ntp({}, { pressed: true, mode: "", before, twice: true });
  assert.match(r.second, /the clock is being set already/);
  assert.equal(r.left, before);
});

test("without its lock it asks nothing, sets nothing and leaves the card alone", async () => {
  const before = "tone=red\nvalue=Not connected\ndetail=wrong password\n";
  const r = await ntp({}, { pressed: true, before, lockIsLink: true });
  assert.equal(r.code, 1);
  assert.match(r.said, /^network: clock not set: cannot open \S+\/ntp\.lock: Too many levels of symbolic links$/);
  assert.deepEqual([r.asked, r.calls, r.commands, r.card, r.left], [0, [], [], "", before]);
});

test("interrupted while it waits, it removes the route and asks no other server", async () => {
  const r = await ntp({ silent: true }, { interrupt: true });
  assert.deepEqual([r.code, r.said, r.asked, r.calls], [1, "network: clock not set: stopped", 1, []]);
  assert.deepEqual(r.commands.map((c) => c.split(" ")[2]), ["replace", "del"]);
});

test("a route that cannot be removed is reported; the clock is set all the same", async () => {
  const r = await ntp({}, { routeStays: true });
  assert.equal(r.code, 0);
  assert.match(r.said, /^network: clock set from the internet\nnetwork: removing the route to the time server failed \(exit 2\)/);
  assert.equal(r.calls.length, 1);
  assert.match((await ntp({}, { routeStays: true, hubExit: 6 })).said, /clock not set: the goggles are busy; nothing was sent; removing the route .* failed/);
});

test("a press on the goggles is answered on the status card for a while; one from a shell is not", async () => {
  const [set, refused, shell] = await Promise.all([ntp({}, { pressed: true }), ntp({}, { pressed: true, mode: "" }), ntp()]);
  assert.match(set.card, /^pid=\d+\nstart=\d+\ntone=green\nvalue=Clock set\n/);
  assert.match(set.left, /\nshort=Joined\n/, "then the link's own card again");
  assert.match(refused.card, /\ntone=red\nvalue=Clock not set\ndetail=join a network first /);
  assert.deepEqual([refused.code, refused.left, shell.card], [1, "", ""]);
});

test("the manifest: a button, the SDK that has tg_clock_set_at", () => {
  const e = manifest.menu.find((m) => m.label === "Set clock");
  assert.deepEqual([e?.run, e?.args, e?.kind, manifest.sdk], ["network", ["ntp"], "action", "^1.10.0"]);
  assert.equal(contract.ntp.floor_s, Date.UTC(2026, 11, 28) / 1000);
});
