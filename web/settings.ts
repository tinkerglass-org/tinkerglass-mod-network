// The network mod's settings (mod.json `config`), checked as the program checks them
// (src/net_config.c). Shared by the panel and `tg network`.
import contract from "../contract.json" with { type: "json" };
import manifest from "../mod.json" with { type: "json" };

/** Which link the switch brings up; there is no off: the switch is the only on/off. */
export type Mode = "hotspot" | "join";
export const MODES: readonly Mode[] = ["hotspot", "join"];
/** Where the radio may scan, join and host (src/wifi_band.c). */
export type Band = "both" | "5low" | "5" | "24";
export const BANDS: readonly Band[] = ["both", "5low", "5", "24"];
/** What stored values and flags said before the rename: `auto` is `both`, as the program reads it. */
export const bandOf = (v: string): Band | undefined => (v === "auto" ? "both" : BANDS.includes(v as Band) ? (v as Band) : undefined);

/** The settings, named as their config keys. */
export const FIELDS = ["mode", "ssid", "psk", "ap_ssid", "ap_psk", "hotspot_5g", "channel", "channel_5g", "band", "country", "hostname"] as const;
export type Field = (typeof FIELDS)[number];

export interface Network {
  mode: Mode;
  ssid: string;
  psk: string;
  ap_ssid: string;
  ap_psk: string;
  hotspot_5g: boolean;
  channel: number;
  channel_5g: string;
  band: Band;
  country: string;
  /** The mDNS name without ".local"; empty: announce nothing. */
  hostname: string;
}

const c = manifest.config;
export const CHANNELS_5G: readonly string[] = c.channel_5g.options;
export const DEFAULTS: Network = {
  hotspot_5g: c.hotspot_5g.default,
  mode: c.mode.default as Mode, ssid: c.ssid.default, psk: c.psk.default, ap_ssid: c.ap_ssid.default, ap_psk: c.ap_psk.default, channel: c.channel.default,
  channel_5g: c.channel_5g.default, band: c.band.default as Band, country: c.country.default, hostname: c.hostname.default,
};
/** The goggles' address on their own hotspot. */
export const AP_ADDRESS = contract.wifi.ap_address;
export const FALLBACK_COUNTRY = contract.wifi.fallback_country;
const countries = new Set(contract.wifi.iso_countries.split(" "));
export const LIMITS = {
  ssidMax: contract.wifi.ssid_max, pskMin: contract.wifi.psk_min, pskMax: contract.wifi.psk_max,
  channelMin: contract.wifi.channel_min, channelMax: contract.wifi.channel_max, hostnameMax: contract.mdns.hostname_max,
};

/** The channel the hotspot runs on, as the program picks it. */
export const apChannel = (n: Pick<Network, "hotspot_5g" | "channel" | "channel_5g">): number => (n.hotspot_5g ? Number(n.channel_5g) : n.channel);

/** The channels band allows, as the program's band_freqs (null: any). */
export function bandChannels(band: Band): number[] | null {
  const span = (a: number, b: number, step: number) => Array.from({ length: (b - a) / step + 1 }, (_, i) => a + i * step);
  switch (band) {
    case "both": return null;
    case "5low": return span(36, 48, 4);
    case "5": return [...span(36, 64, 4), ...span(100, 140, 4)];
    case "24": return span(1, 13, 1);
  }
}

const utf8 = new TextEncoder();

/** Quotes, backslashes and control characters go into hostapd's and wpa_supplicant's files
 *  unescaped, so the program refuses them; `ascii`: anything outside printable ASCII too. */
function badText(s: string, ascii: boolean): boolean {
  for (const ch of s) {
    const u = ch.codePointAt(0)!;
    if (u < 0x20 || u === 0x7f || ch === '"' || ch === "\\" || (ascii && u > 0x7e)) return true;
  }
  return false;
}

/** Why the program would refuse `value` (as stored: numbers in decimal) for `field`, or null. */
export function invalid(field: Field, value: string): string | null {
  switch (field) {
    case "mode":
      return MODES.includes(value as Mode) ? null : "must be hotspot or join (use the Network switch to stop the link)";
    case "ssid":
    case "ap_ssid": {
      const n = utf8.encode(value).length;
      if (field === "ssid" && n === 0) return null;
      if (n < 1 || n > LIMITS.ssidMax) return `must be 1 to ${LIMITS.ssidMax} bytes${n ? ` (this is ${n})` : ""}`;
      return badText(value, false) ? "cannot contain quotes, backslashes or control characters" : null;
    }
    case "psk":
    case "ap_psk":
      if (badText(value, true)) return "cannot contain quotes, backslashes, control or non-ASCII characters";
      return value.length && (value.length < LIMITS.pskMin || value.length > LIMITS.pskMax)
        ? `must be empty (an open network) or ${LIMITS.pskMin} to ${LIMITS.pskMax} characters (this is ${value.length})` : null;
    case "channel":
      return /^\d{1,3}$/.test(value) && Number(value) >= LIMITS.channelMin && Number(value) <= LIMITS.channelMax
        ? null : `must be ${LIMITS.channelMin} to ${LIMITS.channelMax}`;
    case "channel_5g":
      return CHANNELS_5G.includes(value) ? null : `must be ${CHANNELS_5G.join(", ")}`;
    case "hotspot_5g":
      return ["0", "1", "false", "true", "off", "on"].includes(value) ? null : "must be on or off";
    case "band":
      return bandOf(value) ? null : `must be ${BANDS.join(", ")}`;
    case "country":
      return value === "" || countries.has(value) ? null : "must be a two-letter country code in capitals (US, DE, JP …), or empty";
    case "hostname":
      return value === "" || (value.length <= LIMITS.hostnameMax && /^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$/.test(value)) ? null
        : `must be 1 to ${LIMITS.hostnameMax} letters, digits or hyphens, not starting or ending with a hyphen, or empty`;
  }
}

/** The settings as the program uses them: a missing or unusable value is its default, a channel out of range the nearest one. */
export function fromConfig(cfg: Record<string, string>): Network {
  const ch = /^\d+$/.test(cfg.channel ?? "") ? Number(cfg.channel) : DEFAULTS.channel;
  return {
    hotspot_5g: ["1", "true", "on"].includes(cfg.hotspot_5g ?? ""),
    mode: MODES.includes(cfg.mode as Mode) ? (cfg.mode as Mode) : DEFAULTS.mode,
    ssid: cfg.ssid ?? DEFAULTS.ssid,
    psk: cfg.psk ?? DEFAULTS.psk,
    ap_ssid: cfg.ap_ssid ?? DEFAULTS.ap_ssid,
    ap_psk: cfg.ap_psk ?? DEFAULTS.ap_psk,
    channel: Math.min(Math.max(ch, LIMITS.channelMin), LIMITS.channelMax),
    channel_5g: CHANNELS_5G.includes(cfg.channel_5g ?? "") ? cfg.channel_5g! : DEFAULTS.channel_5g,
    band: bandOf(cfg.band ?? "") ?? DEFAULTS.band,
    country: cfg.country || FALLBACK_COUNTRY,
    // as the program reads it: absent or malformed is the default, empty is none
    hostname: cfg.hostname === undefined || invalid("hostname", cfg.hostname) ? DEFAULTS.hostname : cfg.hostname,
  };
}

/** Values as the goggles store them, keyed by config key. */
export function toConfig(n: Partial<Network>): Record<string, string> {
  return Object.fromEntries(Object.entries(n).map(([f, v]) => [f, typeof v === "boolean" ? String(Number(v)) : String(v)]));
}

export function problems(n: Partial<Network>): Partial<Record<Field, string>> {
  const out: Partial<Record<Field, string>> = {};
  for (const [f, v] of Object.entries(n) as [Field, Network[Field]][]) {
    const why = invalid(f, String(v));
    if (why) out[f] = why;
  }
  if (n.mode === "join" && n.ssid === "") out.ssid = "is needed to join a network";
  return out;
}

export type PskState = "default" | "open" | "set";
/** The password without showing it: the public default, none (an open network), or one of the user's. */
export const pskState = (psk: string): PskState => (psk === DEFAULTS.ap_psk ? "default" : psk ? "set" : "open");
