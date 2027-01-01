# Changelog

## 1 January 2027

- **Dates of saves:** the list of saves shows when each one was made. Before, every save had the present date and time.

## 31 December 2026

- **Even frame pacing on Windows** ([#3](https://github.com/boruno-dev/champions-of-norrath-pc/pull/3)). Windows often woke the game several milliseconds late, so pictures came unevenly even at 60 a second. In a comparison on one PC with a limit of 60, about one picture in eight came late (more than 25 ms after the one before); now none did.
- **Local co-op on Windows, experimental** ([#5](https://github.com/boruno-dev/champions-of-norrath-pc/pull/5)): up to four players on one PC with Xbox and DualShock 4 controllers. A second controller switches it on. DualShock 4 now also works over Bluetooth (without vibration). See [Features](docs/FEATURES.md#local-co-op-on-windows-experimental).
- **HD Sprites** ([#2](https://github.com/boruno-dev/champions-of-norrath-pc/pull/2)): sharper menu pictures, icons and large letters, and no more thin lines through text boxes. On by default, can be switched off in PC Settings.
- **Performance overlay** ([#4](https://github.com/boruno-dev/champions-of-norrath-pc/pull/4)): F3 or PC Settings shows the frame rate, or details with a graph. Off by default.

  Thank you to [@jbawgs](https://github.com/jbawgs) for all four.
- **New icon:** the cover picture with the game's logo, the same as on the PS Vita.
- **DualShock 4 over USB on Windows**, with vibration, without Steam Input. Share is Select, Options is Start. Other PlayStation controllers go through Steam Input. See [Controls](docs/CONTROLS.md).

  Thank you to [@jbawgs](https://github.com/jbawgs) for writing and testing this ([#1](https://github.com/boruno-dev/champions-of-norrath-pc/pull/1)).
