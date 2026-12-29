# 🕐 GoldHEN Clock Plugin

> A live, real-time clock that appears on your **PS4 screen** — like a little wall clock hanging in the top-right corner of your TV.

---

## ✨ What it does

| Feature | What it means for you |
|---------|----------------------|
| 🕒 **Live Clock** | Shows the current time on your PS4 screen, updated every second |
| 🌍 **Auto Timezone** | Automatically adjusts to your local time (no need to set anything) |
| 🎮 **R1 + L1 Toggle** | Press **R1 + L1** together to show or hide the clock whenever you want |
| 🔇 **Silent** | No pop-ups or notifications — the clock just works quietly in the background |
| 🔌 **Plug & Play** | Installs like any other GoldHEN plugin |

---

## 📥 How to Install

You don't need to be a programmer to use this! Just follow these steps:

### 1. Get the plugin file
Grab the file called **`goldhen_plugin_clock.prx`** from the `bin/prx_final/` folder.

### 2. Copy it to your PS4
Using FTP or a USB stick, copy the file to this folder on your PS4:

```
/data/GoldHEN/plugins/
```

### 3. Tell GoldHEN to load it
Open the file `/data/GoldHEN/plugins.ini` with a text editor and add this line:

```ini
[default]
/data/GoldHEN/plugins/goldhen_plugin_clock.prx
```

### 4. Enable plugins
On your PS4, go to the **GoldHEN Plugins menu**, make sure plugin loading is turned on, and reload your plugins.

That's it! The next time you start a game, the clock will be ready to use.

---

## 🎮 How to Use

| What you want to do | How to do it |
|---------------------|--------------|
| **Show the clock** | Press **R1 + L1** at the same time |
| **Hide the clock** | Press **R1 + L1** again |
| **Start hidden** | The clock is always off by default when you launch a game |

The clock appears in the **top-right corner** of your screen so it never blocks your gameplay.

---

## 📦 What's inside

```
goldhen_plugin_clock/
├── 📄 README.md          (this file)
├── 📄 Makefile           (build instructions)
├── 📂 source/
│   └── 📄 main.c         (the plugin code)
├── 📂 common/
│   ├── 📄 plugin_common.h
│   └── 📄 plugin_common.c
└── 📂 bin/prx_final/
    └── 📄 goldhen_plugin_clock.prx  (the file you install on PS4)
```

---

## ❓ Frequently Asked Questions

**Q: Do I need an internet connection?**
A: Yes, the first time the plugin loads it needs internet to get the correct time and your local timezone. After that, the clock keeps running on its own.

**Q: Will it block my game?**
A: No! It sits in the top-right corner and doesn't cover anything important.

**Q: Can I use it in any game?**
A: Yes, it works with any game or app running on GoldHEN.

**Q: I don't see the clock — what do I do?**
A: Press **R1 + L1** to turn it on. It starts hidden by default.

**Q: Will it mess up my controller?**
A: No, it only watches for the R1+L1 button combination and doesn't interfere with normal gameplay.

---

## 🏷️ Version

**Current version: 2.03**

*Fixed game crashes, added R1+L1 show/hide toggle, automatic timezone detection, silent operation.*

---

## 🙏 Credits

Made for the GoldHEN community. Built with the GoldHEN Plugin SDK and OpenOrbis toolchain.

---

<div align="center">

⭐ If you like this plugin, give it a star on GitHub!

</div>
