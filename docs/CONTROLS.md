# Controls

Keyboard and mouse and a controller work side by side, without choosing one.

## Keyboard and mouse

| Action | Key | Action | Key |
|---|---|---|---|
| Move | W A S D | Health potion | R |
| Turn the camera | Mouse left / right | Mana potion | F |
| Zoom | Mouse wheel | Change weapon | Q |
| Attack | Left button | Camera behind you | V (while standing still) |
| Spell 1 | Right button | Map | Tab |
| Spell 2 | Space | Character menu | C |
| Use, pick up, talk, open | E | Pause menu | Esc |
| Block | Left Shift | D-pad | Arrow keys |
| Online: write | T | Online: talk | G (hold) |

Every one of them can be changed: **Options -> PC Settings... -> Keyboard and Mouse...** Choose the action, press Enter, press the new key or mouse button. A key
that something else had is taken from it. The last line brings the defaults back. *Camera Left* and *Camera Right* can have keys too, for playing without a mouse.
The keys are kept in `settings.txt`.

### In menus

These are fixed, so no change can lock you out of a menu.

| | |
|---|---|
| Move | W A S D, arrow keys, mouse wheel |
| Accept (cross) | Enter, Space, left button |
| Back (circle) | Esc, Backspace, right button |
| Tabs (L1, R1) | Q and E |
| Square, triangle | F and R |

## Controller

It can be plugged in while the game runs.

- **Windows:** any XInput controller (Xbox and compatible). With no XInput pad connected, the game also reads a DualShock 4 over USB (Share = Select, Options = Start). For multiple controllers and native Bluetooth DS4 input, see [local co-op](FEATURES.md#local-co-op-on-windows-experimental). For other PlayStation controllers, use Steam Input.
- **Linux and macOS:** every controller SDL 2 knows, Xbox and PlayStation ones among them.

| Controller | PS2 | In play |
|---|---|---|
| Left stick | Left stick | Move |
| Right stick | Right stick | Camera and zoom |
| A | Cross | Attack |
| B, Y | Circle, triangle | Spells and abilities |
| X | Square | Talk, open, pick up, save |
| LB | L1 | Change weapon. In menus: previous tab |
| RB | R1 | Block. In menus: next tab |
| LT | L2 | Mana potion |
| RT | R2 | Health potion |
| Left stick pressed | L3 | Camera behind you |
| Right stick pressed | R3 | Map |
| Start / Back | Start / Select | Pause menu / character menu |

What the buttons do is changed on the game's own page, **Options -> Controls**. The game's vibration goes to the controller; it is switched in PC Settings.
