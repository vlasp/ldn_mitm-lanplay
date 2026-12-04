# ldn_mitm-lanplay (vlasp fork): local-wireless games online, over Tailscale

> [!NOTE]
> **This is an unofficial fork** of [Antaite/ldn_mitm-lanplay](https://github.com/Antaite/ldn_mitm-lanplay), branch `tailscale-bsd-system`.
> The original README (Traditional Chinese) follows below.

Changes in this fork:

- **Overlay in English**, using the standard system font like upstream [ldn_mitm](https://github.com/spacemeowx2/ldn_mitm).
- **Works alongside [tailscale-nx](https://github.com/vlasp/tailscale-nx/tree/ldn-system-mitm)** (that fork is required):
  - The `bsd:u` MITM is only registered when the mode is **Internet** at boot. In **Off** and **Same Wi-Fi**, tailscale-nx keeps `bsd:u`, so homebrew such as Moonlight can use the tailnet. Changing to or from Internet needs a reboot.
  - `bsd=system` (or `auto` with a `100.x` server): the module's own sockets go through tailscale-nx's `bsd:s` MITM, so the lan-play relay can be a tailnet address and nothing needs to be exposed to the internet.
  - Over Tailscale, set `pmtu=1200` (Tailscale's MTU is 1280).
- Tested on Atmosphère 1.12.2 / firmware 23.5.0 (Erista, emuMMC). Not affiliated with or supported by the original author.

Example `config/ldn_mitm/lanplay.ini`:

```ini
[general]
mode=internet
pmtu=1200
bsd=system

[server0]
name=My server
host=100.64.0.1   ; your relay's tailnet address
port=11451
```

And in `config/tailscale-nx/config.ini`: `mitm=homebrew,ldn`.

---

