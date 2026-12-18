# File mods

**English** · [Русский](MODS.ru.md)

The launcher now has a **Mods** group: a folder chooser, a master switch, a switch for
each mod and arrows for the load order. Changes take effect at the next launch. An enabled
mod lower in the list has higher priority; when files coincide, the log says which mod
replaced the previous one.

The default folder is `bbport/mods/`, and in the AppImage
`~/.local/share/bbport/mods/`. Unpack a downloaded mod like this:

```text
mods/
  Mod name/
    dvdroot_ps4/
      chr/...
      param/...
      menu/...
```

Also accepted:

- `Mod name/app0/dvdroot_ps4/...` and `Mod name/CUSA03173/dvdroot_ps4/...`;
- an extra wrapper folder, as left by unpacking an archive into a folder with its name:
  `Mod name/Mod name v1.2/dvdroot_ps4/...` (a readme or pictures may lie next to it);
- a mod without `dvdroot_ps4` that holds the game's folders directly: `Mod name/chr/...`,
  `Mod name/parts/...` (`chr`, `parts`, `map`, `menu`, `msg`, `param`, `sfx`,
  `sound`, `font` and the other folders of `dvdroot_ps4`).

The case of names inside a mod does not matter: `DVDROOT_PS4/Chr/C0000.chrbnd.dcx` from a mod
put together on Windows replaces the game's `dvdroot_ps4/chr/c0000.chrbnd.dcx`. Earlier such a
file was added next to it under its own name, and the game did not see it. The launch log shows
how many game files a mod replaced and how many it added: `Mods: 12 game files replaced, 0 added`.
If a mod is meant to replace files but reports `0 game files replaced`, check the paths inside the mod.
ZIP/7z archives must be unpacked first. Ready-made replacements of `dvdroot_ps4` files are
supported: textures, models, parameters, the interface, sound and fonts.
The manager does not merge the contents of two copies of the same `.dcx`/`.bnd` file: the last
replacement wins as a whole.

For a folder already set up for shadPS4, the sibling directory
`CUSA03173-mods/dvdroot_ps4/...` next to `CUSA03173/` works. It is attached automatically,
before the mods of the list. The master switch turns it off too. A folder that contains
`dvdroot_ps4` directly can also be chosen as the mods folder; such a folder
is attached as a whole, without a list of separate mods.
The `-mods` convention was checked against the
[shadPS4 sources](https://github.com/shadps4-emu/shadPS4/blob/main/src/core/file_sys/fs.cpp).

The game's original files are not overwritten. For the duration of a run, a separate
merged tree of links is created in the data directory's `out/mod-game-*`; reads, stat and
directory listings see the chosen replacements and the remaining original files.
The game's `/app0` and `/hostapp` are read-only. Saves stay
in their usual folder and remain writable. On a normal exit or a stop from
the launcher the temporary tree is removed. After SIGKILL or an abrupt shutdown it
may remain; such directories are not used by the next run.

Mods that replace `eboot.bin`, `sce_module` or `sce_sys`, DLL injectors and script
plugins are not supported by this loader. Patches of executable code stay
in the existing `patches/` / `BB_PATCHES` system. Symbolic links inside a mod
are not accepted. Whether a particular mod is compatible with CUSA03173 1.09 is determined by
its author.

To run from a terminal:

```sh
BB_GAME_DIR=/path/to/CUSA03173 BB_MODS_DIR=/path/to/mods bash run.sh
BB_GAME_DIR=/path/to/CUSA03173 BB_MODS_ENABLED=0 bash run.sh
```

The order and the disabled mods are stored in the data directory's `mods.json`:

```json
{"order": ["First", "Second"], "disabled": ["First"]}
```

New folders are enabled automatically and appended to the end in alphabetical order.
`BB_MODS_CONFIG` changes the path of the profile. `BB_MOD_TRACE=1` with `BB_MODS_DIR` prints
the first reads of the files actually attached, for diagnostics.

# Texture packs

Packs with upscaled map textures do not fit into the game's graphics heaps, which are sized
for the PS4 (2287 and 886 MiB). When a heap is full, the game's GPU memory allocations fail:
textures flicker, then the game crashes (code 139 in Iosefka's Clinic, behind which the
Forbidden Woods are loaded, #240). The launch finds such a pack by itself — both one attached
from the mods folder and one already written into the game folder: a map texture larger than
4096 pixels on a side (retail 1.09 has none). Then the `Increased Graphics Heap Sizes` patch is
applied (heaps of 3952 and 2560 MiB, as in the patches for resolutions above 1080p) together
with 9152 MiB of direct memory — about 3.3 GB more RAM. In the log:
`Graphics heaps: larger (a texture pack: dvdroot_ps4/map/m24/m24_0000.tpfbhd has 8192-pixel textures, ...)`.

The first check reads about 8600 entries of the map texture archives (a fraction of a second
on an SSD); the answer is kept in `out/texture-pack.json` until the texture files change.
`BB_LARGE_HEAPS=1` always turns the larger heaps on (for a pack the check does not recognize:
for example, one that enlarged textures to no more than 4096), `BB_LARGE_HEAPS=0` turns them off.

# Third-party patches (shadPS4 XML)

The `patches/` folder in the data directory (in the AppImage `~/.local/share/bbport/patches/`;
in the launcher the **Third-party patches** group, where another folder can also be chosen).
XML patch files in the shadPS4/GoldHEN format are suitable: the `Metadata` entries for
`AppVer="01.09"` and `eboot.bin` are taken, and files with the `TitleID` of other games are
skipped. Whether a patch is on by default comes from the file's `isEnabled`; the choice made in
the launcher is stored in the data directory's `patches.json`:

```json
{"enabled": ["file.xml/Patch name"], "disabled": ["file.xml/Another patch"]}
```

`bytes`, `bytes16/32/64`, `float32/64`, `utf8` and `utf16` lines are supported.
A patch with `mask` lines (a pattern search) or with an address outside the eboot is skipped
as a whole, with a message in the log. Third-party patches are applied after the built-in ones
(`patches/Bloodborne.xml`): where they overlap, the third-party patch wins. From a terminal:
`BB_PATCHES_DIR=/path BB_PATCHES_CONFIG=/path/patches.json bash run.sh`.

Patches that replace pointers in tables (such as `60 FPS++` and `90 FPS++`) are moved by the
loader to the image's actual address. Earlier such patches stopped the launch with the error
`patch overlaps a relocation`.

# TAA sharpening

The `sharpen` and `sharpness` settings now work for TAA as well, in the launcher and in the
game menu. The range is **0…1**; at 0 or with the switch off there is no extra pass.
RCAS is applied to the finished scene before the HUD. The TAA history stores
the color from before sharpening, so that sharpening is not amplified by repeated accumulation.
Flat areas keep their original color, including HDR; no extra buffer is needed.
