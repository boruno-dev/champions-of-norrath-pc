# Set it up on your PC

## 1. What you need

- **Windows 10 or 11, Linux or macOS**, 64 bit, and a graphics card with OpenGL 3.0 or newer (any of the last twelve years)
- About **9 GB** of free space
- **Your own copy of the game, USA version (SLUS-20565)**, and a DVD drive to read it
- The port's program: **`conr.exe`** (Windows), **`conr`** (Linux) or **`Champions of Norrath.app`** (macOS). It contains translated game code, so there is none to download here: [build it from your own disc](BUILDING.md)

## 2. Read your disc

Make an ISO image of your disc (for example with ImgBurn: *Create image file from disc*). It has two layers and is **8,319,303,680 bytes**. If yours is about
half that size, the second layer is missing, and with it the levels of the second half of the game.

Rename the image to **`conr.iso`**.

Open the image (double-click it in the Explorer) and copy the file **`SLUS_205.65`** out of its main folder. It must be 9,249,659 bytes. To be sure:

```powershell
Get-FileHash SLUS_205.65 -Algorithm MD5
```

Linux: `md5sum SLUS_205.65`, macOS: `md5 SLUS_205.65`.

The answer must be `720E3F4892E0E77EECEDF5A922829265`. Anything else is another version of the game and will not work.

## 3. Put the files together

One folder, anywhere you may write (not under *Program Files*):

```
Champions of Norrath/
    conr.exe         the program (Linux: conr, macOS: Champions of Norrath.app)
    SLUS_205.65      the file from your disc
    conr.iso         your disc image, 8.3 GB
```

Start the program (Linux: `./conr` in that folder). The game makes the rest itself: `settings.txt` (your settings), `memcard/` (your saves), `online.txt` (online settings) and
`log.txt` (what the last start did).

## 4. Settings

**Options -> PC Settings...**, in the start menu or the pause menu. Everything changes at once, without a restart: [all settings](FEATURES.md#pc-settings),
[controls](CONTROLS.md).

If a setting leaves you without a picture, delete `settings.txt`: the next start uses your screen's own resolution without a border.

## 5. Playing online (optional)

- **Same network:** nothing to set up. One player hosts, the others see the session in the list. Windows and macOS ask once whether the program may use the network: allow it (Windows: for private networks).
- **Over the internet:** the host's page shows whether the router opened the way.
- **Every player needs the same build.**

Details: [ONLINE.md](ONLINE.md).

## When something goes wrong

| What you see | Cause and cure |
|---|---|
| "Two files of your own copy of the game have to lie beside this program" | `SLUS_205.65` or `conr.iso` is missing or has another name (Windows may hide endings such as `.iso`) |
| Later levels do not load | The image has only one layer: step 2 |
| Linux: "libSDL2 ... cannot open" | SDL 2 is not installed: [BUILDING.md](BUILDING.md#you-need) |
| The controller does nothing | On Windows the game reads XInput controllers (Xbox and compatible). A wired DualShock 4 also works when no XInput controller is connected. For other PlayStation controllers or Bluetooth, use Steam Input |
| Slow with a high internal resolution | Set *Internal Resolution* to 1x |
| A session is not in the list | Not the same network, not the same build, or Windows' firewall |

`log.txt` begins anew with every start: copy it before you start again if the game crashed. It can contain your network addresses if you played online, so look
through it before you pass it on.
