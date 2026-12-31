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
| Mouse Speed | 1 to 10 |
| Vibration | On, Off |
| Keyboard and Mouse... | [the keys](CONTROLS.md) |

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
