# Decisions of the PC version

This version shares its core with the [PS Vita port](https://github.com/Bruno-Viana/champions-of-norrath-psvita), where the PS2 program is translated to C, its libraries
are replaced and its vector programs run as native code. This page has what is
special to the PC.

| Question | Decision | Why |
|---|---|---|
| Renderer | OpenGL, the same commands as the Vita's | One renderer front for both; the PC was the test bed of the Vita port from the start |
| High resolution | Every surface the game draws to is a whole number of times as large, in both directions | The game copies between surfaces by pixel. Whole numbers keep every copy exact; other factors gave seams |
| Any window size | The last picture is made smaller with a filter that takes the mean of all it covers | Lets the inside factor stay a whole number, and gives smooth edges for free |
| Wide screens | Projection and visibility test widened; 2D parts moved to the edges by what they are | Same code as the Vita's 16:9, with the shape as a number |
| 60 fps | The game's own mode, but with whole pictures | The PS2 mode draws even lines in one frame and odd ones in the next. On a television that is a sharp picture; on a monitor it flickered and halved the letters: 520 of 1246 pictures alternated, 3 of 1400 afterwards |
| More than 60 fps | Steps stay 1/60 s; object places, directions and the camera are blended for the drawing and put back | Making the steps shorter would change the game: damage, timers and monsters count steps. Online, all machines must compute the same |
| Blending online | Off, 60 at most | Machines work in step; a wrong value put back late would split the games |
| Texture unpacking | At once, not rationed | The Vita spreads it over frames to keep its 30 fps. On the PC the same rule left holes in the ground: 656 pieces in a hard spin, 47 without it |
| Letters | Made finer once, when the game's letter texture comes by | The letters are stored at half width, in two copies of half height (one for each set of lines). Weaving the copies and cutting edges at half brightness gives clean letters at any size, without a new font and without work per picture |
| Menu keys | Fixed; only the keys in play can be changed | Nobody can lock themselves out of the page that would repair it |
| Settings pages | In the game's own menu system | They look and work like the rest, with the controller too |
| Linux and macOS | SDL 2 for window, sound and controllers in one file (`runtime/sdl_main.c`); Windows keeps its own | One file serves both, and a Windows build needs no library. macOS lets only the first thread touch windows, so there the first thread does only that and the game runs on another |
| The same results on every processor | No fused multiply-add, `char` with a sign, no NEON on 64-bit ARM | Online play compares the state of all machines; one different last digit ends the session |
| Compiler | GCC (macOS: Clang), `-O1` for the game code, `-O3` for the runtime | `-O3` and AVX2 for the drawing code brought about 3 % and were dropped |

## Bugs worth knowing

| Seen | Cause |
|---|---|
| Holes in the ground while turning | The Vita's ration for unpacking textures |
| Flickering menus and films | The half pictures of the PS2's 60 fps mode |
| A junk line at the picture's edge | The game leaves the outermost line undrawn; televisions hid it. The picture is cut by 1.5 of the game's pixels at each edge |

## What limits the frame rate

One thread that turns the game's drawing lists into draw calls. It is the PS2's own order of work (one vector unit, one after the other), so more cores do not help
by themselves. The Vita version replays unchanged parts, and so does this one. Heavy places: about 90 to 120 pictures a second.
