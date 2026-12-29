# Raid Replay for AzerothCore

*[Українською](README.md)*

Records raid fights and plays them back inside the ordinary WoW 3.3.5a client. It is not a video but the fight itself: fly around it, pause, rewind, follow anyone, and watch together with friends.

> The module and the addon speak **Ukrainian**. Button and menu texts are plain strings in the source, so a translation is welcome.

## What it does

- **Records raid bosses by itself.** Trash, practice and dungeons can be recorded by hand.
- **Pause, rewind, speed** from 0.25x to 8x. Everything freezes on pause.
- **Free camera**: fly, walk on the floor, or follow a player.
- **Player log**: abilities used, damage and healing done, damage taken.
- **List of events**: deaths and boss casts. Click one to jump there.
- **Watching together**: invite people, lead the show, put colored marks on the floor.
- **Access**: everyone sees only fights that they or their other characters took part in. The raid leader can open a fight to others.

No core changes and no SQL.

## Requirements

- An **AzerothCore** server (WotLK 3.3.5a) that you build yourself. Tested on the version of November 2, 2026 (`5c5fe0bed`).
- An ordinary 3.3.5a client. The addon is optional but makes everything far easier.

## Installation

### 1. The module

1. Stop `worldserver` and keep a copy of the old file.
2. **Code → Download ZIP**, then unpack into the `modules` folder of your AzerothCore.
3. **The folder must be called exactly `mod-raid-replay`.** GitHub adds `-main` at the end, remove it. The server will not link under any other name.
4. Run CMake again, so that it notices the new module.
5. Build and install the server as usual.

With `git`, this replaces steps 2 and 3 (inside `modules`):

```
git clone https://github.com/nextepleez/mod-raid-replay.git
```

**It works if** the server prints `Loaded 0 raid replays from replays` when it starts.

### 2. The addon, for players

1. Take the folder `addon/RaidReplayUI` from this repository.
2. Put it into `Interface\AddOns` of the client.
3. Check on the character screen under AddOns that **Raid Replay UI** is enabled.

## How to use it

**Record.** Raid bosses are recorded without doing anything. For anything else press the record button that appears in raids and dungeons, or type `.replay record`. The same again stops it. Leaders, assistants and players without a group may record by hand.

**Watch.** Type `/replay` or press Esc and choose the last button. Click a fight, and you are taken to that raid. Controls are at the top, players on the left, events and the log on the right. Click a player to see their log and follow them, click again to let go. Living players and monsters cannot see you, and nothing can kill you.

**Together.** Open a fight, press the invite button, and choose someone. They get a window and may refuse. The leader controls time, the camera is everyone's own. Click a name in the list of viewers to hand over control.

**Without the addon** an invitation arrives as a dialog window, and `.replay menu` opens a menu.

[All commands](docs/commands.en.md)

## Who may do what

| | Took part | Leader of that raid | Game master |
|---|---|---|---|
| Watch | yes | yes | yes, any fight |
| Open the fight to someone else | no | yes | yes |
| Pin it, so it is not deleted | no | yes | yes |
| Delete | no | no | yes |

Access goes by account, so you see the fights of all your characters.

## Settings

Nothing has to be changed. To set your own values, copy `mod_raid_replay.conf.dist` to `mod_raid_replay.conf` in the module settings folder of your server (`configs/modules`). Every option is explained in the file. The most useful ones:

| Option | Meaning | Default |
|---|---|---|
| `RaidReplay.RecordBosses` | Record bosses automatically | 1 |
| `RaidReplay.Directory` | Where recordings are kept | `replays` |
| `RaidReplay.KeepDays` | Delete wipes and manual recordings after this many days, 0 keeps them | 14 |
| `RaidReplay.ManualLimit` | Longest manual recording, minutes | 15 |

Boss kills and pinned fights are never deleted automatically. Ten minutes of a 25-player fight take about 1–2 MB (an estimate).

## If something is wrong

- **The build fails.** Check the folder name (`mod-raid-replay`, without `-main`) and run CMake again.
- **`/replay` does nothing.** The path must be `Interface\AddOns\RaidReplayUI\RaidReplayUI.toc`, with no extra folder in between.
- **The list stays empty.** Type `.replay list`. If the server does not know the command, the module is missing. Also check `AddonChannel = 1` in `worldserver.conf`.
- **A fight was not recorded.** Only raid bosses are recorded by themselves, and fights shorter than 10 seconds are dropped.
- **You cannot start watching.** Not while dead, in combat, in a battleground or arena, in flight, or queued for a dungeon.

## Limits

- On pause, fire, auras and missiles keep moving for a moment: the client draws them on its own.
- Ships and elevators are not replayed, so the Gunship Battle in Icecrown will look wrong.
- Player chat is never recorded, on purpose.
- A new pull within 5 seconds after a wipe ends up at the end of the previous recording.

## State of the project

The module is new. It has been tested in the game with small fights. A full raid of 25 has only been tested with a synthetic recording, so try it on a quiet evening first.

Found a bug? Open an [issue](../../issues) with what you did, what you saw, the version of your core and a screenshot.

## License

[GNU GPL v2](LICENSE), the same as AzerothCore.

World of Warcraft is a trademark of Blizzard Entertainment. This project is not affiliated with Blizzard and contains no game files.
