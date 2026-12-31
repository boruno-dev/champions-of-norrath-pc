# Features of the PC version

## PC Settings

**Options -> PC Settings...**, in the start menu and in the pause menu. Every change works at once and is kept in `settings.txt`.

![The settings page](images/settings.png)

| Setting | Choices |
|---|---|
| Screen Shape | 4:3, 16:10, 16:9, 21:9, 32:9, 48:9 (three screens) |
| Resolution | the usual ones of each shape, 800 x 600 to 11520 x 2160. Any other size: write it into `settings.txt` |
| Internal Resolution | 1x to 4x of the resolution, made smaller for the screen: smooth edges |
| HD Sprites | On by default. Switch on or off during play. |
| Display | Window, Borderless Window, Borderless Full Screen, Full Screen. Alt+Enter changes between window and full screen |
| Frame Rate Limit | 30, 60, 75, 90, 120, 144, 165, 180, 240, 360, Unlimited |
| V-Sync | On, Off |
| Performance Overlay | Off, FPS, Detailed. F3 cycles modes unless bound to a game action. |
| Mouse Speed | 1 to 10 |
| Vibration | On, Off |
| Keyboard and Mouse... | [the keys](CONTROLS.md) |

**Present** measures the time between render-thread presentation attempts, including any wait during the previous swap. It does not measure GPU execution time, monitor refreshes or unique images. **Engine** counts calls to `engineFrameEnd`. **Game Steps** counts `coreGameStep` calls per second, which can fall to zero in menus. The three rates use the same rolling window of about one second. A dash means insufficient samples or an unavailable counter.

**Window** is the drawable area in pixels. **Source** is the presented region in render-target pixels before edge trimming and resizing, excluding unused texture padding. V-Sync and cap show requested settings.

After 100 samples, **1% Low** converts the mean of the slowest 1% of the last 600 presentation intervals to FPS. The graph shows 120 intervals with a line at 16.7 ms. Amber marks intervals over 33.34 ms. Pauses over two seconds reset history. F12 captures the game without the overlay.

## HD Sprites

The desktop renderer combines paired interlaced fields, scales them to four times the field dimensions and skips exact repeated pairs to prevent flicker. It keeps the same on-screen size. Font sharpening stays active when HD Sprites is off. The renderer checks matching glyph positions and texture pixels before combining the two fields.

Changing **HD Sprites** takes effect at the next frame boundary and saves the preference in settings.txt. Off releases cached textures and keeps the sprite alignment fixes. The startup overrides CON_NOSPRITEHD and CON_NOSMOOTH force Off without replacing your preference.

## The picture

- **Wide screens show more of the world.** Nothing is stretched or cut: the projection and the test for what is in view are widened. Text, menus and the health
  bars keep their shape and move out to the edges.
- Films, the inventory and the shops stay 4:3 with black sides, because that is how they were made.
- **Drawn at the resolution you choose**, not enlarged from the PS2's 640 x 448.
- **Sharp text.** The game's letters are tiny pictures. When they are loaded, the port makes them eight times as fine from the disc's own data and cuts clean edges.
- No flickering lines: the PS2 game drew only every other line of a picture at 60 frames a second. This version always draws whole pictures.

| 4:3 | 16:9 |
|---|---|
| ![4:3](images/shape_4_3.png) | ![16:9](images/shape_16_9.png) |

![21:9](images/shape_21_9.png)

## Frame rate

The game's speed never depends on the frame rate. It computes in fixed steps of 1/60 second, as on the PS2; above 60 pictures a second the camera and everything
that moves are blended between two steps.

- Menus, talks, films and online play stay at 60 at most.
- **"Unlimited" is not endless.** Preparing a picture is the work of one processor core for the most part. On the PC this was made on, heavy places run at about 90 to 120
  pictures a second at 1080p, whatever the limit is set to.
- In very wide pictures (21:9 and more) a ground texture can come a moment late when you spin the camera fast: the game's own memory for textures is full then.

## Controls

Keyboard and mouse with free choice of keys, and controllers with vibration, all at the same time. See [CONTROLS.md](CONTROLS.md).

## Online play

Up to four players, one PC each: over the internet or the same network, with names, passwords, a session list, ping, text and voice chat. See [ONLINE.md](ONLINE.md).

## Saves

In `memcard/` beside the program, as ordinary files in the PS2's own folder layout, the same as the PS Vita version's: copy the folder to take your heroes from one to the other.

## Differences from the PS2 game

- Internet Game leads to new pages. The PS2's lobby needed Sony's servers, which are gone.
- When the host kicks a player or the connection is lost, players go on alone instead of being thrown back to the title.
- Pictures of buttons in the game's texts are the PS2's.
- The sound chip's reverb is not imitated (the game seems to keep it off).

## Local co-op on Windows (experimental)

Connecting a second controller automatically enables the virtual multitap. It stays attached until exit so unplugging a controller preserves player slots. Use the game's local multiplayer setup or Add/Remove Players. The keyboard and mouse share player one.

Connect up to four XInput controllers or DualShock 4 pads in any combination. DS4 supports USB and Bluetooth input, with rumble on USB only. Startup order is XInput, wired DS4, then Bluetooth DS4. New devices fill vacant slots without moving connected players. To pick the order, connect controllers one at a time after startup. Avoid mapping the same DS4 to XInput at the same time, as it may appear twice.

To join an open inventory, press Cross (Xbox A) on another controller. Two players can use inventory at once. The game may offer memory card slots 1-A through 1-D. All share the same `memcard/` folder.

To run the simulated four-player input test after a Windows build, use `bash tests/local_pad_test.sh` in MinGW, setting `B` if the build directory differs from `build`.
