# What was optimized

Everything the Performance Edition changes compared with
[KiddRwxSsj's SRB2 Vita 0.5.1](https://github.com/KiddRwxSsj/srb2-vita) (commit `0b2853c`).
Changes made 13 to 16 December 2026.

The sleeping objects, cheaper collision checks, render thread, culling, benchmark and the whole
port were already there in 0.5.1 and are KiddRwxSsj's work. This version builds on them.

**The levels are complete by default: no object is removed or moved** unless you lower Enemy Amount or
Spike Amount in the menu (see below). The game logic shortcuts work in
single player only. They are off in netgames and demos, where the game has to run exactly like on PC.

## Results

Version 1.0, played on a real Vita with the 60 FPS limit, 3D models on, Sonic with Tails following:

| Zone | Result |
| --- | --- |
| Greenflower to Deep Sea | near 60 FPS, some hiccups |
| Castle Eggman | 30 to 60 FPS |
| Arid Canyon | steady 60 FPS |
| Red Volcano | runs smoothly (was below 30 FPS before its fixes) |
| Egg Rock, Black Core | not played through on a Vita yet |

These are what the player saw, not benchmark results.

## Game logic

On the Vita most of the time goes into running thousands of objects 35 times a second.

1. **Level sections, "zones"** (`vitazones`, on). A level is divided along its star posts. Objects
   far away, in sections you are not in, stop completely until you come near.
   - Levels with 2000 or more objects get one section per star post and a smaller awake area around
     the player (`vitazonelevel`: Normal, Strong, Max).
   - Always awake: players, bosses, missiles, enemies that are chasing you, moving or timed objects,
     objects added by mods, and anything attached to you or a boss.
   - Anything touched, hit or pushed by a moving floor wakes up.
   - Not used in split screen, NiGHTS and special stages, or levels with fewer than three route points.
2. **Sleepers are skipped in the object list itself** (`vitafastskip`, on), so a sleeping object no
   longer has to be loaded from the Vita's slow memory every tic just to find out it is asleep.
3. **Shorter sleep distance** (`vitasleepdist`, 1024). 0.5.1 used 4096 under the name `dormantdist`.
4. **Spikes and stalagmites can sleep** (`vitadormantspikes`, on). They stay solid and still hurt.
   Pop-up spikes do not sleep, so their rhythm does not change (but see 6).
5. **Moving floors and crushers** (`vitasectorskip`, on). Each object was checked twice per move. The
   second check is skipped for things that cannot be crushed.
6. **Spikes riding moving floors** (`vitaspikeride`, on) skip their collision check when far away.
   - New in 1.1 (`vitaspikefar`, on): the floor itself no longer gives each far away spike on it a full
     check at every move. The spike just follows the floor. Those checks also kept the spikes awake.
   - New in 1.1 (`vitaspikewait`, on): **pop-up spikes** only count their timer until they are due to
     move, with the same rhythm. Castle Eggman 1 has over 800 of them.
7. **Big mines** (`vitaminefast`, on) bob without being re-registered on the map every tic, and skip
   movement checks when idle and far away.
8. **Crushclaws** (`vitaaithrottle`, on) look for a player every 4th tic instead of every tic. They
   react at most 3 tics later, less than a tenth of a second.
9. **Scenery that cannot touch anything** (`vitadecorskip`, on), such as flag parts, monitor sparkles
   and invisible markers, skips its collision check.
10. **Far away lavafalls** (`vitafarfire`, on) only count their timers, and keep the same rhythm.

## Graphics

11. **Lighting of 3D floors.** The game rebuilt the light lists of every visible piece of these
    sectors in every frame, because a "moved" flag was never cleared. Now they are rebuilt only when
    something in them changes. This helps every level with water, lava or platforms.
12. **Things out of view are skipped** (`gr_thingculling`, on): off to the side, above, below, or
    behind the fog when the far clip is in use.
13. **Faster sky check.** Deciding whether the sky is visible stops as soon as the answer is known.
14. **Rain and snow in groups** (`vitarainbatch`, on) instead of one draw call per drop.
15. **3D models made of several pieces are joined** when loaded, so each needs one draw call. A
    Crawla took three. All 165 models together went from 218 pieces to 165.
16. **3D models are drawn by the render thread** (`vitamodelqueue`, on). The game used to stop and
    wait for each one.
17. **Shadow images** are looked up by number instead of by name.

## Loading and memory

18. **Level preloading** (`vitapreload`, on). Textures, sprites and models load during the loading
    screen instead of when they first come into view, within time and memory limits.
19. **Missing model textures** are searched for once, not again in every level in the middle of play.
20. **Memory leak fixed.** Copies of textures from earlier levels stayed in memory until the game
    could run out of it. They are now freed between levels.
21. **Smaller 3D models in memory**, and a leak of their index data fixed.

## Fewer enemies and spikes, your choice

Not needed for normal play since 1.1.1. New in 1.1, under **Options > Video Options > Level**. Both are Full by default, which is the original level.

| Menu | Setting | Choices |
| --- | --- | --- |
| Enemy Amount | `vitaenemies` | 25%, 50%, 75%, Full |
| Spike Amount | `vitaspikes` | 25%, 50%, 75%, Full |

They count from the next time a level loads, and always leave out the same ones. Bosses, big mines,
Spring Shells and objects with a tag always stay. They do nothing in netgames, demos, record attack,
NiGHTS and special stages.

With both at 50%, the game logic of the 21 main levels together took about 13% less time than with
both at Full (Vita3K, at the start of each level). Levels full of spikes gain the most.

## Added, not an optimization

- **Sonic-Stop** (`sonicstop`, on). Circle brakes on the ground and does a ground pound in the air.
  Turn it off under Options > Player 1 Controls. It does nothing in netgames.
- New home screen icon, background and start button.

## Fixed in 1.1.1: speed settings stuck off

The speed settings without a menu entry were saved in `config.cfg`. Early builds had section sleep
(`vitazones`) off and saved that, and closing the game during a title screen demo could save all sleeping
as off. Every later version then kept it off without showing it, which made Deep Sea take two to three times as
long in game logic (Vita3K). These settings are no longer saved, and old saved values are ignored.

Found on a real Vita with `vitadormant "Off"` in its `config.cfg`. With 1.1.1 it runs as it should again,
with every enemy and spike in place.

## Off by default

These can change how the game plays and have not been tested enough:

| Setting | What it does |
| --- | --- |
| `vitachasesleep` | Far away enemies sleep even while chasing you (also in the Options menu) |
| `vitabarrelsleep` | Idle TNT barrels far away sleep |
| `vitaguardthrottle` | Egg Guards look for players every 4th tic |
| `vitastaticfar` | Far away motionless objects check their position every 8th tic |

## If something looks wrong

Type the setting's name and `off` in the console, for example `vitazones off`. `vitadormant off`
turns off all sleeping. Since 1.1.1 these last until you close the game; put the line in `autoexec.cfg` to
keep it. The changes without a name in this list (11, 13, 15, 17, 19 to 21) have no switch.

## How it was checked

Mostly in the Vita3K emulator, comparing the game with each change on and off:

- Light lists: over 540,000 comparisons of old and new in all 21 main levels, no differences
- Sky check: over 50,000 comparisons, no differences
- Skipped objects: about 52,000 checked in nine levels, none were in view
- Joined models: all 165 compared with the originals, no differences
- Red Volcano: flames, lava and lavafalls in the same places at the same times

- Spikes in 1.1: position, timer and state of every awake spike in Deep Sea and Castle Eggman compared
  with the new shortcuts on and off, also while switching between near and far, no differences
- 1.1 against 1.0 in Deep Sea and Castle Eggman, 11 places, two runs each: 9% less time in game logic

The emulator could not show 3D models, so those were only seen on a real Vita.
