# Online play

Up to 4 players, one PC each. One of them is the host. PCs and PS Vitas can be in the same session when both have the same build (tested with the Vita version in an emulator).

## Host a session
Start New Game -> Internet Game -> Create New Game. Make or import a hero, then set the session name, password (optional), 2 to 4 players,
"internet + network" or "same network only", and voice chat. The session page shows your two addresses: "Same network" and "Internet".
When everybody is "Ready", press cross. Triangle sends the marked player away.

## Join a session
Start New Game -> Internet Game -> Join Existing Game. Import or make a hero. The list shows name, difficulty, level of the host's hero (red: more than 8 levels
from yours), players, a lock for a password, and the ping. Triangle joins by a typed address such as 203.0.113.7:36100.

## Over the internet without touching the router
1. The program asks the router to open its port (UPnP) while the session is open. If the page says "Open: friends can join with this address", give them that address.
2. If the router refuses, a list server is needed. It also gives you the internet session list. Run `python3 server/conr_server.py` on a computer that is
   always on and reachable from the internet (UDP port 36110), and write its address after `server=` in `online.txt` (beside the program) on EVERY PC.
   It introduces the PCs to each other so that no player opens ports, and passes packets on where that fails.
Without 1 and 2 only players on the same network can join.

## Chat
T: write a message, Enter sends it. Hold G: talk, with the microphone Windows uses. Both keys can be changed. "Voice Chat" can also be always on or off.

## Security
Everything between the PCs is encrypted (Monocypher); the password is never sent. Packets are checked before the game sees them, wrong passwords are rationed.
Limits: players on the internet can see the host's address; without a password anybody can join; a player with a changed game can still spoil a session,
which then ends with everybody going on alone. All need the same build.

## How the game behaves online
All PCs compute the same game in step, so everybody waits for the slowest PC or connection. Different frame rates are fine: one that draws fewer pictures computes up to four steps for each, so the game keeps its speed down to about 15 pictures a second. Resolution, shape and frame rate limit may differ.

| | |
|---|---|
| Friendly fire | None: players cannot hurt each other. |
| Trading | No trade window. Drop the item in the inventory (triangle); the other picks it up. Quest items cannot be dropped. |
| Gold | Goes entirely to the player who picks it up. |
| Experience | With 2 or more living players a kill gives 75 %; the killer gets 60 % of that and each other living player 40 %. Fallen players get none. |
| Saves | At a save point, each player on their own memory card and only their own hero. The save works offline and online. |
| Load Game, Add/Remove Players | Not possible online (grey). |
| A player in a menu | Nothing pauses. A "..." bubble is over that hero, who can still be hit. Saving asks everybody to be free: "Players Busy". |
| Shops | A shopkeeper opens the shop for every player at once; each buys with their own gold. |
| Changing level | Everybody goes together; portals wait for all players. |
| Death | A living player at a save point raises the fallen one, with half health. All dead: everybody goes back to the last check point. |
| Host's Kick Player | The kicked player goes on alone (the PS2 game froze 10 s and went to the title). |
| Exit Multiplayer | Back to the title; the others play on. |
| The host leaves, or the connection is lost | Everybody goes on alone in their own game (the PS2 game went to the title). |
| Joining later | Not possible: players join before the start. |

The PS2 game's lobby was a separate program of Sony's on the disc (BG/DATA/SRS.BIN). It offered: an account with a login, public games (a list with name and
players), private games (you had to know the name), 2 to 4 players, kick, cancel. Here: the same without account and login; private = a password.
New here: password, difficulty, level and ping in the list, encryption, joining by address, the text page and the talk key (the PS2 game needed a USB keyboard and headset).
The program has functions for friends, ignore lists and chat rooms, but the game's lobby pages do not use them.

## Tests
python tests/net_test.py, tests/upnp_test.py; gcc tests/gamepkt_test.c. Environment variables: CON_NETBC, CON_NOUPNP, CON_IMETEST, CON_NETSAY, CON_VOICETEST, CON_NETBAD,
CON_NETLEAVE, CON_NETKICK, CON_NETDIF, CON_NETSTAT, CON_NETWARP="<frame> <level> ...".
