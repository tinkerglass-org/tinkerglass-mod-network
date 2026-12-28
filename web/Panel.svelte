<script lang="ts">
  import { onMount } from "svelte";
  import type { PanelClient } from "#tg/panel";
  import { AP_ADDRESS, BANDS, CHANNELS_5G, DEFAULTS, FALLBACK_COUNTRY, fromConfig, invalid, LIMITS, problems, pskState, toConfig, type Band, type Field, type Network } from "./settings.ts";

  let { client }: { client: PanelClient } = $props();
  let stored = $state<Record<string, string>>({});
  /** Text being typed that is not saved (yet, or because the check refuses it). */
  let typed = $state<Partial<Record<Field, string>>>({});
  /** Fields left with text the check refuses: their error shows, also while typing on. */
  let refused = $state<Partial<Record<Field, true>>>({});
  let showPsk = $state(false);
  let busy = $state(false);
  let ready = $state(false);
  let message = $state("");
  let readMessage = $state("");

  const n = $derived(fromConfig(stored));
  const ap = $derived(n.mode === "hotspot");
  const fiveGhz = $derived(ap ? n.hotspot_5g : n.band !== "24");
  const sf = $derived(ap ? "ap_ssid" : "ssid");
  const pf = $derived(ap ? "ap_psk" : "psk");
  const psk = $derived(pskState(n[pf]));
  const locked = $derived(busy || !ready);
  const channels = Array.from({ length: LIMITS.channelMax - LIMITS.channelMin + 1 }, (_, i) => LIMITS.channelMin + i);
  const BAND_TEXT: Record<Band, string> = {
    both: "Both: 2.4 and 5 GHz, any channel",
    "5low": "5 GHz channels 36 to 48",
    "5": "5 GHz below 5.725 GHz",
    "24": "2.4 GHz only",
  };
  const refusals = $derived(problems(n));

  let reads = 0;
  let active = true;
  async function readConfig() {
    if (busy) return;
    const read = ++reads;
    try {
      const config = await client.getConfig();
      if (active && read === reads) { stored = config; ready = true; readMessage = ""; }
    } catch (error) {
      if (active && read === reads) readMessage = error instanceof Error ? error.message : String(error);
    }
  }
  onMount(() => {
    void readConfig();
    const timer = setInterval(() => void readConfig(), 5000);
    return () => { active = false; clearInterval(timer); };
  });

  const shown = (f: Field) => typed[f] ?? String(n[f]);
  const error = (f: Field) => (refused[f] && typed[f] !== undefined ? invalid(f, typed[f]) : null);

  async function save(f: Field, v: Network[Field]) {
    const values = toConfig({ [f]: v });
    busy = true;
    message = "";
    ++reads;
    try {
      await client.setConfig(values);
      if (!active) return;
      stored = { ...stored, ...values };
      if (typed[f] === undefined || typed[f] === String(v)) {
        delete typed[f];
        delete refused[f];
      }
    } catch (error) {
      if (active) message = error instanceof Error ? error.message : String(error);
    } finally {
      if (active) { busy = false; void readConfig(); }
    }
  }
  /** A text field: saved when it is left with text that passes the check, else kept with the reason. */
  function typing(f: "ssid" | "psk" | "ap_ssid" | "ap_psk" | "country" | "hostname", v: string, left: boolean) {
    typed[f] = v;
    if (!left) return;
    if (invalid(f, v)) refused[f] = true;
    else void save(f, v);
  }
</script>

<section class="stack net" aria-labelledby="network-settings">
  <h4 id="network-settings">Network</h4>
  <label class="small field mode">Mode
    <select id="network-mode" value={n.mode} disabled={locked} onchange={(e) => save("mode", e.currentTarget.value as Network["mode"])}>
      <option value="hotspot">Hotspot: the goggles host a Wi-Fi network</option>
      <option value="join">Join: the goggles join your Wi-Fi network</option>
    </select>
  </label>

  <p class="small muted">The mode picks the link; the switch at the top of More → tinkerglass → Mods → Network on the goggles turns it on and off. Names and passwords are set here: the goggles have no keyboard.</p>

  {#if n.mode === "hotspot" && psk === "default"}
    <div class="note warn small" role="alert">
      <strong>The hotspot password is the public default, <code>{DEFAULTS.ap_psk}</code>.</strong>
      <span>Anyone nearby who knows it (it is in the README) can join the hotspot. Set your own below.</span>
    </div>
  {:else if psk === "open"}
    <div class="note warn small" role="alert">
      <strong>No password: {n.mode === "hotspot" ? "an open hotspot" : "an open network"}.</strong>
      <span>Anyone in range can join it.</span>
    </div>
  {/if}

  {#if fiveGhz}
    <div class="note warn small" role="alert">
      <strong>5 GHz Wi-Fi in the goggles can disturb DJI drones and the analog picture.</strong>
      <span>{ap ? "Turn 5 GHz hotspot off" : "Set the join band to 2.4 GHz"} unless you need 5 GHz.</span>
    </div>
  {/if}

  <div class="grid">
    <label class="small field">{n.mode === "hotspot" ? "Hotspot name" : "Network name"}
      <input id="network-ssid" type="text" value={shown(sf)} disabled={locked} autocomplete="off" spellcheck="false"
        aria-invalid={!!error(sf)} oninput={(e) => typing(sf, e.currentTarget.value, false)} onchange={(e) => typing(sf, e.currentTarget.value, true)} />
      {#if error(sf)}<span class="err">Not saved: {error(sf)}.</span>
      {:else if refusals[sf] && typed[sf] === undefined}<span class="err">{n.mode === "hotspot" ? "The hotspot" : "The link"} will not start: the name {refusals[sf]}.</span>
      {:else}<span class="muted">1 to {LIMITS.ssidMax} bytes, no quotes or backslashes.</span>{/if}
    </label>
    <div class="field small">
      <label for="network-psk">{n.mode === "hotspot" ? "Hotspot password" : "Network password"}</label>
      <div class="row nowrap">
        <input id="network-psk" type={showPsk ? "text" : "password"} value={shown(pf)} disabled={locked} autocomplete="off" spellcheck="false"
          aria-invalid={!!error(pf)} oninput={(e) => typing(pf, e.currentTarget.value, false)} onchange={(e) => typing(pf, e.currentTarget.value, true)} />
        <button type="button" class="ghost" onclick={() => (showPsk = !showPsk)} aria-pressed={showPsk}>{showPsk ? "Hide" : "Show"}</button>
      </div>
      {#if error(pf)}<span class="err">Not saved: {error(pf)}.</span>
      {:else}<span class="muted">{LIMITS.pskMin} to {LIMITS.pskMax} ASCII characters, no quotes or backslashes; empty: an open network.</span>{/if}
    </div>
    {#if n.mode === "hotspot"}
      <label class="small field"><span>5 GHz hotspot</span>
        <input id="network-hotspot-5g" type="checkbox" checked={n.hotspot_5g} disabled={locked} onchange={(e) => save("hotspot_5g", e.currentTarget.checked)} />
      </label>
      {#if n.hotspot_5g}
        <label class="small field">5 GHz channel
          <select id="network-channel-5g" value={n.channel_5g} disabled={locked} onchange={(e) => save("channel_5g", e.currentTarget.value)}>
            {#each CHANNELS_5G as c (c)}<option value={c}>{c}</option>{/each}
          </select>
          {#if refusals.channel_5g}<span class="err">The hotspot will not start: channel {n.channel_5g} {refusals.channel_5g}.</span>{/if}
        </label>
      {:else}
        <label class="small field">2.4 GHz channel
          <select id="network-channel" value={n.channel} disabled={locked} onchange={(e) => save("channel", Number(e.currentTarget.value))}>
            {#each channels as c (c)}<option value={c}>{c || "Automatic"}</option>{/each}
          </select>
          {#if refusals.channel}<span class="err">The hotspot will not start: channel {n.channel} {refusals.channel}.</span>{/if}
        </label>
      {/if}
      <label class="small field">Hotspot country
        <input id="network-country" type="text" maxlength="2" value={shown("country")} disabled={locked} autocomplete="off" spellcheck="false"
          aria-invalid={!!error("country")} oninput={(e) => typing("country", e.currentTarget.value, false)} onchange={(e) => typing("country", e.currentTarget.value, true)} />
        {#if error("country")}<span class="err">Not saved: {error("country")}.</span>{/if}
        {#if refusals.country}<span class="err">The saved country {refusals.country}.</span>{/if}
        <span class="muted">Empty uses {FALLBACK_COUNTRY}. Use the country where the goggles are and check local rules for outdoor use.</span>
      </label>
    {:else}
      <label class="small field">Join band
        <select id="network-band" value={n.band} disabled={locked} onchange={(e) => save("band", e.currentTarget.value as Band)}>
          {#each BANDS as b (b)}<option value={b}>{BAND_TEXT[b]}</option>{/each}
        </select>
      </label>
    {/if}
  </div>

  <p class="small muted">
    Switch it on at the top of More → tinkerglass → Mods → Network on the goggles (the same switch turns it off; the page says why when it does not connect); Screen Cast then streams over it. These settings apply at once: a link that is up comes up again with them.
    {#if n.mode === "hotspot"}The goggles' address on their hotspot is <span class="mono">{AP_ADDRESS}</span>.{:else}The goggles' address is given by your network (your router lists it).{/if}
    Watch Screen Cast with <code>tg screencast --discover</code>; its stream has no password, so anyone on this network can watch it.
  </p>

  <h4 id="network-mdns">mDNS</h4>
  <label class="small field mode">Name
    <input id="network-hostname" type="text" maxlength={LIMITS.hostnameMax} value={shown("hostname")} disabled={locked} autocomplete="off" spellcheck="false"
      aria-invalid={!!error("hostname")} oninput={(e) => typing("hostname", e.currentTarget.value, false)} onchange={(e) => typing("hostname", e.currentTarget.value, true)} />
    {#if error("hostname")}<span class="err">Not saved: {error("hostname")}.</span>{/if}
    {#if refusals.hostname}<span class="err">The saved name {refusals.hostname}.</span>{/if}
    <span class="muted">With the mDNS switch on (More → tinkerglass → Mods → Network) the goggles answer to <span class="mono">{n.hostname === "auto" ? "tinkerglass-<id>" : n.hostname || "…"}.local</span> with the IPv4 address of each network that is up: the Wi-Fi link and USB alike, also without the Network switch, and list themselves as <span class="mono">_tinkerglass._tcp</span> for DNS-SD browsing. <span class="mono">auto</span>: tinkerglass- and the last four digits of the Wi-Fi MAC, so every goggles differs; the goggles show the full name under the mDNS switch. Empty: announce nothing. IPv4 only; the name is not checked against other devices.</span>
  </label>
  {#if readMessage}<p role="alert">{readMessage}</p>{/if}
  {#if message}<p role="alert">{message}</p>{/if}
</section>

<style>
  .net { gap: 12px; min-width: 0; }
  .mode { max-width: 460px; }
  select { width: 100%; min-width: 0; }
  h4 { font-size: 15px; margin: 0; }
  .grid { display: grid; gap: 12px; grid-template-columns: repeat(auto-fit, minmax(min(220px, 100%), 1fr)); max-width: 720px; }
  .field { display: grid; gap: 5px; font-weight: 560; align-content: start; min-width: 0; }
  .field > span { font-weight: 400; }
  .nowrap { flex-wrap: nowrap; gap: 6px; min-width: 0; }
  .nowrap input { flex: 1; min-width: 0; }
  input[aria-invalid="true"] { border-color: var(--bad); }
  .err { color: var(--bad); }
</style>
