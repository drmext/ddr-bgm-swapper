# BGM hook

Replace menu music and sound effects with your own. Optionally cycle through multiple replacements.


## Setup

`bgm_64bit.ini` has one settings section, then one section per sound you want to replace.

```
[bgm]
enabled=1
log=1
regenerate=1
tracks=tracks
cache=cache
ffmpeg=ffmpeg.exe
random=1
shuffle=1
loop=1

[bgm_menu.xwb:BGM_ENTRY]
files=song.flac@30|other.mp3
start=0
```

`enabled=0` leaves the game audio alone. `log=1` writes `bgm_64bit.log` next to the dll.

Put your mp3, wav, opus, flac, or ogg files in the tracks folder. `ffmpeg.exe` has to be there too, or named by `ffmpeg=`.

## Which sound

A section name is the bank file, a colon, then the wave name:

```
[bgm_menu.xwb:BGM_RESULT]
[se_normal.xwb:se_start_game]
```

`files` is a list separated by `|`. An empty list leaves that sound stock. A file that will not decode is skipped. The rest of the list still plays.

`start` is how many seconds to skip into the file. A single file can override that with `@` and a time: `song.flac@90`.

Some banks are packed inside an archive with the same name. `se_normal.xwb` is inside `se_normal.arc`, and the hook serves a rebuilt copy of that archive.

## How the list plays

`random=1` picks the first song at random when the game starts. `random=0` starts at the first file.

`shuffle=1` then plays every other file once, in a random order, before any file plays again. The song that just ended is not the first song of the next pass. `shuffle=0` follows the list in order.

Menu music and other sounds the game streams will move to the next file while you stay in the game. A short effect inside an archive plays one file. The next file in that list is used the next time the game opens the archive.

`loop=1` loops the clip, including short sound effects. `loop=0` plays each clip once.

There is no volume control. If a replacement is too loud or too quiet, that is the file itself.

## Cache

`regenerate=1` rebuilds the replacement and saves it under `cache`. The first launch after a new or changed list takes longer, because each file is decoded once.

`regenerate=0` reuses that save. It does not open your tracks folder or ffmpeg. A change to a `files` line is ignored until you set `regenerate` back to `1` and start the game again. `random`, `shuffle`, and `loop` still apply to menu music. A short effect inside an archive keeps the clip from the last rebuild until you regenerate.
