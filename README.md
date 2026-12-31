# Network

The goggles on a network, for other mods: [Screen Cast](../screencast/README.md) streams over it.
Mods ask this one for a link instead of running radio code themselves.

Two modes, `hotspot` and `join`, shown on the goggles and in the app as **Hotspot** and **Join**
(settings, the CLI, the state file and `network up hotspot|join` use the lower-case values).

- **hotspot** (the default): the goggles host a WPA2 hotspot `ap_ssid` (default `tinkerglass`, password `ap_psk`, default
  `tinkerglass`) on 2.4 GHz channel 6 by default, or 5 GHz channel 36 when **5 GHz hotspot** is on;
  address `192.168.4.1/24`, DHCP 192.168.4.50 to .150 from
  dnsmasq. No gateway or DNS is handed out, so a PC keeps its own internet route.
- **join**, Join: the goggles join the Wi-Fi network `ssid` (2.4 GHz by default, kept to `band`) with `psk`
  (empty: open) and take an address by DHCP (busybox udhcpc, no default route is added).
- **DJI's Wi-Fi comes first**: `dji_network` owns the radio while the goggles' own Wi-Fi is on.
  While a hostapd or wpa_supplicant not ours runs, `up` refuses with its pid and touches nothing.
  It stops only the processes it started (pidfiles in its run directory) and leaves the driver
  loaded. The check runs once, before the radio is touched: DJI's Wi-Fi turned on while a bring-up
  is under way, or while the link is up, is not refused (there is no lock both sides take); its
  daemons are never signalled, and `down` leaves the interface alone while they run.
- **Security**: the default hotspot password is public; change `ap_psk` (8 to 63 ASCII characters).
  Names and passwords with quotes, backslashes or control characters are refused rather than
  escaped. Unreadable or oversized settings do not start a link. If the saved settings disappear
  while connected, the link stops instead of switching to the default hotspot.

## Settings (`tg network`, the app's Network panel, the goggles' Network page)

On the goggles, More → tinkerglass → Mods → Network starts with the switch, then the link's status, then the
settings. Names, passwords and the country are set in the web app or with `tg network` (the goggles have no
keyboard): the page lists the ones the mode uses under "Set in the web app", a password only as set, not set or
the default.

| Key | Default | |
|---|---|---|
| `mode` | `hotspot` | which link the Network switch and a plain `network up` bring up: `hotspot` or `join`. It does not turn anything on or off: the switch does (below) |
| `ssid` | empty | `join` only: the network to join, 1 to 32 bytes, no quotes, backslashes or control characters |
| `psk` | empty | `join` only, a secret setting: empty (open) or 8 to 63 printable ASCII characters, same exclusions |
| `ap_ssid` | `tinkerglass` | `hotspot` only: the hotspot's name, same rules as `ssid` |
| `ap_psk` | `tinkerglass` | `hotspot` only: the hotspot's password, same rules as `psk`. Not secret: the goggles' Network page shows it, for typing it on a phone |
| `hotspot_5g` | off | `hotspot` only: turn on to use 5 GHz. A stored `channel_5g` alone does not turn it on |
| `channel` | `6` | 2.4 GHz hotspot channel, 1 to 13 |
| `channel_5g` | `36` | 5 GHz hotspot channel: `36`, `40`, `44`, `48` |
| `band` | `24` | join scanning and association only: `both`, `5low`, `5`, `24` (below) |
| `country` | `US` | 5 GHz hotspot country; a saved ISO country code wins, empty uses the default |
| `hostname` | `auto` | the mDNS name, `<hostname>.local` ([mDNS](#mdns)): `auto` (also a missing or malformed value) is `tinkerglass-<id>`, a saved id or else the last four hex digits of the Wi-Fi MAC; otherwise 1 to 63 letters, digits or hyphens, none at either end; empty announces nothing. Applies live, to the mDNS switch only. `tg network` does not take `--hostname`: set it with `tg config network hostname=<name>` or in the web panel |

They apply at once: while a link is up, its holder sees a change of the mode or of the settings that
mode uses, takes the link down and runs `up` again; a link that is down
uses them when it next comes up. `tg network` and the panel check each value as the program
does ([web/settings.ts](web/settings.ts)) and refuse a bad one. `tg config network` hides
the join password unless `--show-secrets`, and the goggles show it only as set or not set; that masks it only: `config/network.conf` holds both passwords in plain
text, readable by any process on the goggles. Set the country in the web panel or with `tg network`.

For compatibility, `tg network --channel_5g=off` turns 5 GHz off and a numbered `--channel_5g`
turns it on. To save a new channel without using it, pass `--hotspot_5g=off` too. The goggles'
separate channel picker never changes the toggle.

```sh
tg network                                        # show (the password only with --show-psk)
tg network --mode=hotspot --ap_psk='a long passphrase' --hotspot_5g=off --channel=11
tg network --mode=hotspot --channel_5g=36 --country=DE
tg network --mode=join --ssid=home --psk='example-passphrase'   # --psk= for an open network
tg dev open network                               # the switch: starts the link, or stops it when it is up
```

### One switch

Whether the link runs is one thing: the switch at the top of More → tinkerglass → Mods → Network (`network toggle`, or `network up` and
`network down`; the state file says which). `mode` only picks which link a press brings up, so a
press starts the last mode saved in settings, from the web panel, or with `tg network` or `tg config network`.
A refused press keeps it. A one-shot `network up hotspot|join` runs that mode without changing the saved choice.
A fresh install uses `hotspot`. Change the public hotspot password before switching it on. The flow for a
network cast is Network on, then Screen Cast: Screen Cast streams over the link while it is up and
uses USB otherwise; it never starts one.

**From 0.2.0**: `off` is not a mode any more (a stored `mode=off`, or any unknown value, reads as the hotspot, and
`tg network --mode=off` and `tg config network mode=off` are refused: stop the link with the switch), and the band `auto` is called `both`
(`band=auto` in a stored file or on the command line still reads as `both`). `network up` without a mode
brings up the configured one and no longer exits 3 for `off`.

The hotspot was stored as `ap` before it was named `hotspot`: a stored `mode=ap` reads as the hotspot,
which is the default anyway; `--mode=ap` and `network up ap` are refused.

### Band

A DJI O3 air unit sends its video to the goggles on 5725 to 5850 MHz and listens for them on 2.4
and 5.8 GHz (DJI's O3 specifications); the goggles' Wi-Fi radio sits in the same housing as their
receiver. 5 GHz Wi-Fi in the goggles was seen to disturb DJI drones' links and the analog picture,
so both modes default to 2.4 GHz, and Home, the panel, the settings' help and `band_warning` warn
while 5 GHz is selected. 2.4 GHz is a DJI band too; nothing warns about it.

A 5 GHz choice saved before 2.4 GHz became the default (`hotspot_5g` on, a `band` other than `24`)
is set back to 2.4 GHz once, by the first `up` after the update, which logs it. A choice saved after
the update but before that `up` is set back with it; one made later stays.

`band` limits where a join can scan and associate:

| `band` | Channels | |
|---|---|---|
| `both` | any | 2.4 and 5 GHz, the driver's choice |
| `5low` | 36 to 48 (5180 to 5240 MHz) | the hotspot's `channel_5g` choices are the same channels, but a join has no channel to choose, so this stays a band |
| `5` | 36 to 64, 100 to 140 | every 5 GHz channel whose 20 MHz stays below 5725 MHz |
| `24` | 1 to 13 | 2.4 GHz only, the default |

- **join**: wpa_supplicant scans and joins only on the band's channels (`freq_list`, `scan_freq`)
  and never scans in the background (`bgscan=""`). When the network is not found in time, one
  passive scan of every channel (it listens, it does not transmit) tells whether it is there outside
  the band, and the error names those channels. Associated outside the band (the driver chose) is a
  failure, and so is a wider channel that reaches 5725 MHz around an allowed primary (80 MHz on
  channel 140 spans 5650 to 5730 MHz). The check uses `wpa_cli signal_poll`'s `WIDTH` and both
  centre frequencies. Without a width, an off-primary centre implies at least 80 MHz; a second
  centre implies 80+80 MHz. Without either hint only the primary's 20 MHz can be checked. When
  the firmware roams outside the band the holder takes the link down.
- **5 GHz hotspot**: with no override, hostapd uses `US` (`wifi.fallback_country` in
  `contract.json`). US/channel 36 is a known working combination on these goggles,
  **not a worldwide regulatory domain**. There is no country detection or setup step. The CLI
  and panel show the configured country; `network status --json` reports the live link's `country`.
- **Local rules:** channels 36 to 48 are low-power, indoor-only in some regions. You are responsible
  for using the correct country and complying with local power and outdoor-use rules. Set the actual
  country with `tg network --country=CC` or in the web panel, or turn **5 GHz hotspot** off.
- `status --json` and `signal` report `band_setting`, `allowed_mhz` (`null` for `both`), where the
  radio is (`band` `2.4|5|6`, `channel`, `freq_mhz`) and `band_warning` while it is on
  5 GHz. The hotspot uses 20 MHz (`ieee80211n` without HT40).

## The program: `mods/network/bin/network`

```
network up [hotspot|join]         bring the link up (the configured mode, or the one named) and wait for the address
network down                      take it down, whoever brought it up
network down --holder=PID:START   take it down only if that holder (as `up` printed it) still holds it
network status [--json]
network signal [--json] [--peer IP]   the link's signal strength, as JSON
network toggle                    the menu entry: down when up, else up
network ntp                       set the goggles' clock from the internet (below, Set clock)
```

Run it with the environment of a mod's program (`TG_RUN_DIR` = `$TG_RUN_ROOT/network`,
`TG_CONFIG_FILE` = the absolute `TG_PATH_CONFIG "/network.conf"`, as the menu passes it); a program of
another mod sets these two for the child.

`up` is idempotent: when the link is already up it changes nothing and prints the state with
`changed=0` (a different requested mode fails: `network down` first). A caller behind another
`up` shares its result: if that attempt fails, the caller fails rather than starting a second
cold join. Behind a `down` it waits, then makes one attempt. Budget `network.up_ms` (90 s in
`contract/device.json`) for that wait and one cold join (driver load, interface, association
and DHCP). On success the interface has an address and one process named `network` stays behind,
the **holder**, whose pid and start time are in the state file. The holder takes the link down on
SIGTERM (`network down`, or `tgd` stopping the session, which stops every program of the install
area), when hostapd (and dnsmasq for `hotspot`) or wpa_supplicant is gone, when a joined network
moves outside `band`, or when the settings it came up with change (it reads them every
`network.hold_poll_ms`; a mode named on `up`'s command line is not a change). Before it does, it marks
the state `stopping`, and an `up` meanwhile waits for the teardown and brings the link up again.
After a settings change the holder reserves `starting` for its
child under the state lock. The child runs `network up [mode] --restart` (internal), only while
that reservation still names it. A concurrent `down` cancels the restart; an old `down --holder`
cannot take down the new holder. SIGTERM during bring-up undoes whatever the starter acquired.

`down --holder=PID:START` checks the holder under the same lock `up` and `down` take: when the
link is held by exactly that process (pid and start time), it is taken down and stdout is
`changed=1`; otherwise nothing changes, stdout is `changed=0` and stderr says why (exit 0 both).
A `down` cancelled while waiting for the state lock returns 1 without changing the link.

Exit status: `0` done; `1` failed (the reason on stderr, lines starting `network: `); `2` usage. The same lines go to
`$TG_RUN_DIR/network.log` (the earlier run in `network.log.1`).

Stdout of `up` and `status` is the state without internal starter identity, plus one line: `changed=0|1` for `up`,
`configured=hotspot|join` for `status`. `status --json` prints one object with the same fields but
`start` (`pid` and `since` as numbers, `null` when down) and the band fields above. The password is
never printed or stored in the state.

`signal` always prints one JSON object (`--json` is accepted and changes nothing): `link`, `mode`,
the band fields, `rssi_dbm`, `link_mbps` and `signal_error`. A joined link reads `wpa_cli
signal_poll` (`AVG_RSSI` first). A hotspot reads `hostapd_cli all_sta`: with `--peer IP` the
station that has that address in the ARP table (the viewer), else the weakest station, never an
average. Without a reading there it falls back to `/proc/net/wireless`. On fw 01.00.1600 the
driver gives hostapd no `signal=` per station and `/proc/net/wireless` has no row in AP mode, so a
hotspot answers `rssi_dbm: null` with `signal_error: "no signal reading"`. The link down is an
answer (`signal_error: "the link is down"`, exit 0), not a failure. A hotspot whose `hostapd_cli
status` gives no `freq` reports the channel of the `hostapd.conf` it was started with, not the
settings (the holder brings it up again with those within a second).

### State file `$TG_RUN_ROOT/network/network.state`

`key=value` lines, mode 0644, replaced atomically:

```
state=up                 starting | up | stopping (the file is absent or stale when down)
link=wifi                the kind of link (below)
mode=join                hotspot | join
pid=1234                 the holder; live when /proc/<pid>/comm is "network" and its start time is start
start=8812345            the holder's start time (field 22 of /proc/<pid>/stat); a reused pid has another
interface=wlan0
address=192.168.68.70    empty while starting
ssid=home
since=1764937000         unix seconds
band=5low                the band setting the link came up with
country=                 hostapd country on a 5 GHz hotspot, empty otherwise
starter_pid=1233         the process that reserved this attempt, retained when the holder takes over
starter_start=8812300    its /proc start time, paired with starter_pid
```

A reader checks `state=up`, that `pid` is alive (not a zombie) with comm `network` and the recorded
`start`, and uses `address`. The holder republishes address changes; `network status` and an
already-up `network up` read the interface's current address. A file whose process is gone or whose
pid was reused is stale: the next `up` replaces it, and `down` resets the interface it names
(unless DJI's Wi-Fi runs). `up` and `down` take an exclusive lock on `network.state.lock` while they decide what the
file means, the holder publishes itself and marks its teardown under it, and the file is published
complete.

### Home

The mod's row and card on the goggles' Home, its line in the LIVE footer and its two pills come from
`status` in the run directory ([docs/mods.md](https://github.com/tinkerglass-org/tinkerglass/blob/main/docs/mods.md), Home), written whenever the state
file changes and by the holder each poll, only when its text changes. It names the state's `pid` and
`start`: hotspot (green, the name, address and how many devices, one `device` line each: complete
rows of the ARP table on its interface, named from dnsmasq's leases), join (the network, address
and `signal`'s dBm as bars; amber below `network.weak_dbm`), starting or stopping (amber). While
the link is down there is no file and Home shows Off. A press that brings nothing up leaves a red file without `pid`
that says why and what to do, until the next state change replaces it; the Network page shows it under the switch:

| Cause | Reading | Line under it |
|---|---|---|
| join without a network name | Not connected | Set the network name and password in the web app |
| another setting the program refuses | Check the settings | the program's reason |
| DJI's Wi-Fi on | DJI's Wi-Fi is on | Turn the goggles' own Wi-Fi off first; nothing was touched |
| the network not joined (wrong password, out of range, outside `band`) | Not connected | the program's reason |
| anything else | Could not start | the program's reason |

The link's `up` tells them apart by its return value (`NET_FAIL_*` in `src/net_internal.h`); the log keeps the
full reason. The switch is on while the state file's holder lives.

### Asking for a link from another mod

Add `"requires": ["network"]` and run `TG_PATH_CURRENT "/" TG_NETWORK_BIN` (the SDK's macros from
`tg_contract.h`; no shell, so nothing is expanded) with fork/exec and the two variables above,
argv `network up`, and allow it `TG_NETWORK_UP_MS` (SIGTERM on your own stop undoes the bring-up).
Read stdout. With `changed=1` the link is yours: keep `pid` and `start` and release it with argv
`network down --holder=<pid>:<start>`, which leaves a link that someone else has brought up since
(after a `network down` by the user) alone. With `changed=0` you did not bring it up: do not take
it down. One consumer owns a link: a second one that got `changed=0` loses it when the owner
releases it or the user takes it down, and sees that in `network status`.
Screen Cast only reads `network status`: it never acquires a link and never releases one.

## Links

Each mode names a link kind (`src/net_link.c`): `hotspot` and `join` are **wifi**. The CLI, the state
file and the holder do not depend on the kind; a link is three functions: `up` (configure the
interface and its address, and serve DHCP where the goggles host the network; or the reason, with
everything undone), `down` (idempotent, also what an earlier run left) and `alive` (the holder polls
it). `ssid` in the state file is empty for a link that is not Wi-Fi.

**usb-ethernet** (the goggles as a USB Ethernet device, CDC NCM) is a possible second kind and not
implemented: a mode (`usb`), its settings and a link. The NCM function would come from core's USB
mode, which builds the gadget within the controller's endpoint budget (`device/runtime/boot/boot.rc`),
not from the link; how is still to be agreed with the maintainer. The link would configure the
interface that mode provides and serve DHCP on it; consumers would not change, they read the same
state. One link is up at a time: before a second one can be up beside Wi-Fi, each link needs its own
daemons, because `wifi_down()` stops every daemon recorded in the run directory and resets the
`wlan` interface.

## Wi-Fi bring-up

`src/wifi*.c`; paths, tools and timeouts under `wifi` in `contract.json`.

- When no `wlan*` interface exists it makes sure `/data/misc/wifi/wifi_board_config.ini` exists
  (the driver reads it at load; copied once from `/vendor/firmware/wifi_board_ww.ini`, as DJI's
  `dji_network` does; DJI's file is never replaced: the one stock path docs/safety.md I1 allows),
  loads `cfg80211.ko` and `sprdwl_ng.ko` and waits up to 10 s for the interface.
- hostapd and wpa_supplicant run as the `wifi` user with control sockets in `sockets/` in the run
  directory (DJI's `/data/misc/wifi/sockets` is left alone): the program hands them their config
  and records their pids itself (they cannot write a pidfile in its run directory), also when
  their start failed or was stopped, finding the process by name and its config path on the
  command line. A daemon whose record cannot be written is stopped and `up` fails: `down` finds
  only what is recorded.
- The holder's polls (association, frequency) ask wpa_supplicant's control socket directly, from an
  abstract-namespace address: nothing is created in the run directory, which is on flash, each poll
  (`wpa_cli` would bind and remove a client socket there every time).
- Every bring-up command is killed by a stop (`tgd` kills the program 3 s after its SIGTERM); the
  rollback's commands are not.
- wpa_supplicant does not scan by itself on this driver: the program asks for a scan every 6 s
  until `wpa_state=COMPLETED`, at most 20 s ("wrong password or out of range" after that).
- The DHCP "script" of udhcpc is this program itself (`udhcpc -s`): no shell script to ship, and
  the leased address is set by the same code as the hotspot's. udhcpc runs once (`-q`); the script
  must record the lease (`dhcp.lease` in the run directory) for bring-up to succeed. The holder
  renews it at half its lifetime (`udhcpc -r <address>`, preserving a matching address and prefix).
  A renewal counts only when the script refreshes the record, not on udhcpc's exit status alone.
  Retries every `wifi.dhcp_retry_ms` cannot extend the old lease; a missing, malformed or expired
  record takes the link down.

## Set clock

**Set clock** (More → tinkerglass → Mods → Network, or `network ntp`) takes the time from a public NTP server and
sets the goggles' clock with the platform's `tg_clock_set_at` (SDK 1.10.0), which also keeps it while the goggles are
off. NTP has no time zone, so the goggles keep theirs: set it once with `tg clock sync` or "Sync clock" in the app.
The status card below the button says for a few seconds that the clock was set, or why not; so does `network.log`. Then the card
is back as it was, also one that says why a network was not joined.

- It needs a joined network with internet access. The hotspot has none.
- A join adds no default route, and the goggles have no resolver. So the servers are fixed addresses
  (`ntp.servers` in `contract.json`, time.cloudflare.com's), and each gets a route of its own through the network's
  router while it is asked, also when the command is interrupted; one that cannot be removed is reported. Everything else on the
  goggles stays offline.
- One request a server, checked as RFC 4330 asks: only the server's own address, the echo of 8 random bytes, a
  server that has the time, and a date from 2026-12-28 to 20 years later.
- It runs only when pressed, never on connecting: the time jumps, so not while recording or flying.
- The Goggles 3 save the time through DJI's 2.4 GHz service. Set while that is stopped, as with Analog on, it is lost
  at the next restart unless the service runs again before.
- **On the goggles** (one Goggles 3, fw 01.00.1600, 2026-12-28) over a home Wi-Fi network it corrected a
  clock 10 minutes ahead and left no route behind, once from a shell and once with the button.

## mDNS

A second switch, **mDNS** (More → tinkerglass → Mods → Network, below the Network switch), makes the goggles
answer to `<hostname>.local` (setting `hostname`, default `auto`: `tinkerglass-<id>`) with their IPv4 address, so a PC
reaches them by name instead of an address, and list themselves for DNS-SD, so a PC can find them without knowing
the name. It does not depend on the Network link: it answers on every interface that is
up, running, multicast-capable and has an IPv4 address, whether that is the hotspot or joined Wi-Fi (`wlan0`) or
the USB network (`rndis0`, 192.168.60.2). It is off after a boot, like the Network switch.

- **IPv4 only.** It answers A (and ANY) questions with the address of the interface the question arrived on, never
  another interface's. A question for AAAA is answered with an NSEC saying the name has no other type, so a resolver
  does not wait for an IPv6 address; no IPv6 is announced or answered.
- **A name of their own.** `auto` makes the name `tinkerglass-<id>`; the id is the last four hex digits of the Wi-Fi
  MAC, the same on every interface. It is read from DJI's copy, `/data/misc/wifi/softmac.bin`, which is there before
  the Wi-Fi driver loads. (The goggles have no `ro.serialno`, and all of them report the same USB serial.) Without
  that file the id is random, kept as `device_id` in the mod's data folder; an id kept there wins over the MAC. A name
  you set replaces it.
- **DNS-SD (RFC 6763).** Each goggles lists one instance, named like the host, of the service type
  `_tinkerglass._tcp`: `dns-sd -B _tinkerglass._tcp` (macOS), `avahi-browse -rt _tinkerglass._tcp` (Linux) or
  `dns-sd -L <name> _tinkerglass._tcp local` give every goggles' name and address, whatever they are called. The
  SRV record has port 0 (a discovery-only entry, as Apple's `_device-info._tcp`: there is no service behind it, the
  other mods bring their own ports); the TXT record has `txtvers=1` and `id=<id>`, the same four digits as the
  default name. A browse is answered with the instance's SRV, TXT and the address along, the type enumeration
  (`_services._dns-sd._udp.local`) with the type, and the announcements carry PTR, SRV, TXT and A. A web page
  cannot send mDNS, so the app cannot browse; the goggles show the name on the mDNS row (More → tinkerglass → Mods →
  Network: `Announcing`, then the name).
- **Changes are followed.** The interfaces are rescanned every second and at once when the kernel reports a link or
  address change (netlink): a new interface or address is announced twice, one second apart; an address that goes
  is withdrawn (a goodbye with TTL 0) while the interface is still there. Stopping withdraws every address.
  `hostname` is read each second: a rename withdraws the old name and announces the new one, without restarting
  anything.
- **A process of its own**, `mods/network/bin/network_mdns`: `toggle` (the switch), `up`, `down`, `status` and `run`
  (foreground). Its state file `$TG_RUN_ROOT/network/mdns.state` starts with `pid` and `start` like the Network
  state file, then `tone`, `value` (`Announcing` or `Idle` for an empty name), `hostname` and one
  `interface=<name>\t<address>` line per interface it answers on. The log is `mdns.log` in the same folder.
  Up and down, and the stop on SIGTERM, take the process down without leaving the state behind; a state file
  naming a process that is not a `network_mdns` (a reused pid) is not trusted.
- **What it does not do.** No probing or conflict resolution: a second device with the same name is not noticed. No
  known-answer suppression (a reply a peer already has is only redundant), no queries of its own, no DNS-SD subtypes.
  No random delay of 20 to 120 ms before a browse reply (RFC 6762 6), so the replies of several goggles on one network
  can collide. Only a sender on the interface's own subnet is answered, a multicast reply leaves out the records that
  went out on that interface less than a second ago, and unicast ones are limited to 20 a second. A resolver that does
  not use port 5353 (`dig -p 5353 @224.0.0.251`) gets a unicast reply with a TTL of 10 s.
- **On the goggles** (Goggles 3, SELinux permissive) it was checked over `rndis0`: resolving, browsing, the goodbye
  and `up`/`down`. The PC needs an address in 192.168.60.0/24, which the goggles do not hand out. Not checked: Wi-Fi
  clients and SELinux enforcing. Without netlink the scan alone finds changes, up to a second late (the log says so).

The values are in `contract.json` (`mdns`).

## Tests

`test/mdns.test.ts`: the packet code on hand-built packets (`test/mdns_driver.c`: questions, NSEC, QU, legacy,
compressed and malformed input, DNS-SD, announcements), then the program built for the host (`-DTG_MDNS_HOST_TEST`: another
port, the loopback interface counts) on Linux: answers over UDP, DNS-SD browses, the default name and its stored id, the live rename, `up`/`down`/`toggle`/`status`,
a stale state file, a taken port.
`test/network.test.ts` (Linux and a C compiler): the program built for the host with
`-DTG_WIFI_HOST_TEST`, a fake root (`TG_WIFI_ROOT`) and a command log (`TG_WIFI_DRY_RUN`): configs,
command order, refusals, board ini, stale daemons, down, the command runner (exit status, timeout,
stop), udhcpc's script and the lease renewal, band (scan lists, the out-of-band verdict, the
hotspot toggle and country, roaming out), `signal`, and the CLI contract (state file, holder,
`changed`, exit codes, toggle, `status --json`). `test/settings.test.ts`: the checks the app and
`tg network` share. Screen Cast's `test/net_ask.test.ts` runs its side against this program.
