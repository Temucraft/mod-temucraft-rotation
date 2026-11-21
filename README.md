# mod-temucraft-rotation

An AzerothCore module for the Temucraft server. It sends the [Hekili (Temucraft)](https://github.com/Temucraft/Hekili-Temucraft)
priority helper what the 3.3.5 client can't tell its addons, so the suggestions work more like they do on newer
clients. The addon is its own repository; this module only answers it.

## What it sends

The addon asks with an addon message to itself (prefix `HKR`, text `HI`). From then on, while the player is in
combat (every 0.5 s) and now and then outside it (every 3 s):

| Message | Meaning |
|---|---|
| `S~<melee>~<ranged>~<spell>~<range>:<count>,...` | Total haste in percent, with every buff and debuff counted (3.3.5 addons only see haste rating), and the number of enemies fighting you or your group within each range. 3.3.5 nameplates only know their creature while it is your target, focus or mouseover, so an addon alone can't count a pack. |
| `T~<guid>:<seconds>,...` | Time to die of up to 10 nearby enemies in combat (your target first), from their health over the last 10 seconds. The GUID is written like the client's `UnitGUID` (`0xF130...`). Enemies whose health isn't falling are left out. |
| `OK~1` | Answer to `HI`. |

`BY` stops the messages. Players who don't use the addon get nothing.

An enemy counts when it is alive, hostile, in combat, attackable by you and fighting you or your group (you or a
group member is on its threat list, or it is attacking one of you or your pets).

Without this module the addon still works, from what the client knows.

## Install

Put the folder in `modules/`, re-run CMake and build. No SQL. Settings are in `mod-temucraft-rotation.conf.dist`
(copy it to `mod-temucraft-rotation.conf`).

## Cost

Only players whose addon asked are checked: one search for enemies within 40 yards every half second in combat,
and a few small messages. Out of combat once every 3 seconds.
