# goldhen_plugin_clock

Live UTC realtime clock shown in the **top-right corner** of the PS4 screen, as a GoldHEN plugin. The clock also shows the console's country, resolved from its public IP address.

## How it works

1. **Network** — initialises the PS4 network stack (`sceNetInit` / `libSceNet`).
2. **Country lookup** — performs a plain DNS A-record query to `8.8.8.8:53` for `ip-api.com`, then issues an HTTP `GET /country` to `ip-api.com:80` to get the country code (self-contained; no `gethostbyname`, which the stub toolchain does not export).
3. **NTP time sync** — sends an NTP client request (UDP port 123) to `pool.ntp.org`, parses the transmit timestamp, and converts NTP epoch (1900) to Unix epoch (1970).
4. **On-screen clock** — opens `libSceVideoOut`, obtains the framebuffer, and renders `HH:MM:SS <country>` in white using an embedded 5×7 bitmap font, right-aligned in the top-right corner. The display refreshes every second.
5. **Fallback** — if the VideoOut framebuffer cannot be obtained, the clock is still written to the kernel log (`klog`) every second so the plugin remains useful.

## GoldHEN plugin syntax

Follows the standard GoldHEN plugin entry points (see `GOLDHEN_PLUGIN_SETUP.md` in the GoldHEN repo):

```c
attr_public const char *g_pluginName;
attr_public const char *g_pluginDesc;
attr_public const char *g_pluginAuth;
attr_public uint32_t g_pluginVersion;

int32_t attr_public plugin_load(int32_t argc, const char *argv[]);
int32_t attr_public plugin_unload(int32_t argc, const char *argv[]);
s32   attr_module_hidden module_start(s64 argc, const void *args);
s32   attr_module_hidden module_stop(s64 argc, const void *args);
```

The plugin spawns two pthreads on load (`time_thread` for NTP/country, `render_thread` for the display) and stops them on unload.

## Build

Requires the GoldHEN build environment (`goldhen/` repo with the OpenOrbis toolchain and SDK):

```bash
cd /home/hp/proj/git/goldhen_plugin_clock
source /home/hp/proj/git/goldhen/env.sh
make
```

Output:

```
bin/prx_final/goldhen_plugin_clock.prx
```

## Install on PS4 (GoldHEN 2.3+)

1. Copy the plugin:
   ```
   bin/prx_final/goldhen_plugin_clock.prx -> /data/GoldHEN/plugins/
   ```
2. Add its path to `/data/GoldHEN/plugins.ini`:
   ```ini
   [default]
   /data/GoldHEN/plugins/goldhen_plugin_clock.prx
   ```
3. Enable plugin loading in the GoldHEN Plugins menu and (re)load plugins.

## Requirements / caveats

- An active Internet connection on the PS4 is required (NTP + `ip-api.com`).
- The framebuffer is assumed to be 32-bit RGBA8888. If your PS4 firmware uses a different pixel layout, colours may appear off until the format is read from `sceVideoOutGetBufferInformation`.
- This was compiled and linked successfully on the host; runtime behaviour (VideoOut/framerbuffer access) should be verified on a real PS4 running a compatible GoldHEN version.

## Files

```
Makefile          standalone Makefile (points at $OO_PS4_TOOLCHAIN / $GOLDHEN_SDK)
source/main.c     plugin implementation
common/           plugin_common.h/c + git_ver.h (from GoldHEN repo)
bin/prx_final/    built .prx