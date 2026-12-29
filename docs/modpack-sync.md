# Updating and sharing the modpack and the exe (the rollback Cemu, patches 0241 - 0242, 0247 - 0250, 0260)

The user: "Can you make a system for the rollback cemu that allows updating/sharing modpack/executables after doing research on quick
reload file replacement". Part 1 is the research (each point marked **[E]** established: read in Cemu's source or measured here,
**[I]** inferred from what was read, **[?]** open: not checked, needs a test in game). Part 2 is the design, part 3 what was built and
how it was tested, part 4 what is left.

## 1. Research

### 1.1 Replacing files in Cemu while it runs

Cemu's game-file replacement is graphic packs' `content/` (and `aoc/`, `code/`) folders, laid over the title's files with
`fscDeviceRedirect`.

- **[E]** The redirect tree is built once per pack object: `GraphicPack2::LoadReplacedFiles` (guarded by `m_patchedFilesLoaded`) walks
  the pack's folders (`_iterateReplacedFiles`) and calls `fscDeviceRedirect_add(virtualPath, file_size, hostPath, m_fs_priority)` for
  each file, when the pack is activated for a title (`GraphicPack2::ActivateForCurrentTitle`, from `CafeSystem.cpp` at the title's start).
- **[E]** The redirect tree is global and never cleared: deactivating a pack does not take its entries out, and an entry of equal or
  higher priority is not replaced by a later add. A pack switched off and on again in the same Cemu run keeps its old entries.
- **[E]** A directory listing of a redirected folder reports the size captured when the entry was added (`fstUtil.h`:
  `dirEntry->fileSize = subnode->fileSize`), not the file's size now. Opening the file goes to the host file
  (`FSCVirtualFile_Host::OpenFile`, no content cache): its bytes are read as they are on disk at that moment.
- **[E]** Packs can replace the exe: `code/` maps to `/internal/current_title/code/` (`GetInternalVirtualCodeFolder`), which is where the
  RPX is read from.
- **[E]** The pack list itself is read at Cemu's start (`GraphicPack2::LoadAll` in `main.cpp`'s `CemuCommonInit`, run right after the
  settings load, before the game list): every folder under `graphicPacks` with a `rules.txt` is a pack. The Graphic Packs window's reload
  is `ClearGraphicPacks` + `LoadAll`. Which pack is on, and its presets, is Cemu's settings (`graphic_pack_entries`, keyed by the
  `rules.txt` path relative to the user folder, `GetNormalizedPathString`; `_disabled` marks one off).
- **[I]** So a file replaced in a pack's folder while the game runs is read with its new bytes at the game's next open of it, but a
  listing still gives the old size, a new file is not in the tree, and a removed one is still listed. Whether the game uses the listing's
  size or its own is the game side (1.2).
- **[E]** Restarting the title inside Cemu: `CafeSystem::ShutdownTitle` (calls `Smash4Probe::OnTitleShutdown`, `GraphicPack2::Reset`,
  unmounts) exists, and coreinit's `OSLauncherThread` does an in-process shutdown / prepare / launch, but Cemu's own "Close game"
  (`MainWindow::EndEmulation`) says "unfinished - memory leaks and crashes after repeated use (after 3x usually)". The probe's state is
  per process (statics everywhere; 0147's hashes are computed once per run: `RbNetHashStart` returns when `s_netHashes` is set).
- **[E]** The RPX is read once, at the title's start (`fsc_extractFile(_pathToExecutable)` in `LoadMainExecutable`); a changed exe needs
  a new title start. Where the exe file is on disk: the update's (or base's) `code/<name>` when the title is a plain folder
  (`TitleInfo::TitleDataFormat::HOST_FS`), a pack's `code/` folder, or inside a `.wua` / `.wud` / NUS title (not writable).
- **[E]** Shader and pipeline caches are keyed by the title id (`shaderCache/transferable/{titleid}_shaders.bin`, the pipeline cache
  likewise) and loaded at each title start, so a restart costs the same compile-free cache load whether it is done in process or by a
  new Cemu process; a changed exe whose shaders are the same keeps its cache **[I]** (the cache is per title, not per exe hash).
- **[E]** On Windows a file another process has open without share-delete can't be renamed over; Cemu opens game files through its host
  device. An apply done with no game running (Cemu's start, before `LoadAll`) has nothing open.

### 1.2 The game's side (docs/hot-reload-research.md)

- **[E]** Smash 4 reads its resource table (`resource/` / `packed` index) once at boot. A loose file in `patch/` with the same size is
  picked up at its next fresh load only if it is not loaded already; a shorter or removed file makes the Reading thread wait forever; a
  longer one is cut at the old size; a new file is never asked for. The developer reload paths are off in the retail exe.
- **[E]** Fighter and stage params are read again at each match; ACMD is parsed in place from the loaded file.
- **[I]** So no update can be applied safely while the game runs: any changed size, any new or removed file, and the exe all need a
  restart of the game, and even same-size changes are unreliable (loaded files stay). Both PCs must restart before their next match
  anyway, because the netplay hello (0147) and the room check (0236) compare the files as the game loads them.

### 1.3 The exe

- **[E]** The exe can't be swapped under a running title (1.1); a new title start reads it.
- **[E]** Measured on the user's exes (local only, not in the repository): the RPX's code and data are zlib sections (`SHF_RPL_ZLIB`);
  a raw binary delta of vanilla v288 to the modpack's exe is 22.1 MB (essentially the whole file: compressed sections shift). Inflating
  every compressed section first (each one re-deflates to the exact same bytes: level 9 / memLevel 8 for the modpack's big sections,
  level 6 for the others and for vanilla) gives a delta of 1.13 MB (2 KiB blocks; 575 KB with 512 B blocks, but a 1.4 MB signature).
  Two versions of the modpack's exe: raw 10.9 MB, inflated 45 KB. Finding the levels takes about 6 s for the 60 MB image.
- **[I]** Fastest correct path: delta over the inflated image, rebuilt by re-deflating each section with its recorded level, checked by
  the whole file's SHA-256; then a new title start (a Cemu restart on the game: 1.4).

### 1.4 Restart: in process or a new Cemu

- **[E]** The in-process restart path is marked unfinished by Cemu itself (1.1), and this fork's probe keeps per-run state.
- **[I]** A new Cemu process started on the game (`Cemu -t <title id>`, `LaunchSettings`' `--title-id`) after this one closes is the
  reliable path: the apply runs at its start, before the packs load (nothing open, the pack list and settings read after the change),
  and every per-run cache (0147's hashes, the probe) starts clean. Its cost is Cemu's start plus the game's boot (the shader cache is
  loaded either way). The old Cemu saves its settings when it closes, so the new one waits for it to exit before it reads them
  (`CEMU_SMASH4_MODSYNC_WAITPID`), or the old one's save would undo the pack switches.

### 1.5 Prior art

- Dolphin netplay: the host picks the game; every player must have the same game (by its game id / revision; an MD5 check of the disc
  can be run from the netplay window). "Sync Saves" sends the host's save data for the session (optionally every Wii save, for
  romhacks whose save differs), "Write Save Data" decides whether it is kept; "Sync AR/Gecko Codes" syncs which codes are enabled but
  "will not transfer new codes between players"; "Strict Settings Sync" forces volatile settings the same. The host is authoritative
  for what is synced; the game itself is never sent. Sources: Dolphin's netplay guide (mirror:
  https://br.dolphin-emu.org/docs/guides/netplay-guide), issue 11319 (all Wii saves synced:
  https://bugs.dolphin-emu.org/issues/11319), issue 12417 (save import limits: https://bugs.dolphin-emu.org/issues/12417).
- Slippi (Melee): the launcher updates its Dolphin builds automatically for everyone ("Automatic Dolphin updates for EVERYONE", Slippi
  Launcher 2.0.0: https://github.com/project-slippi/slippi-launcher/releases), so netplay versions match without players copying files;
  the game itself (the ISO) stays each player's own and is checked, never sent.
- Project+ (Brawl): its netplay build is a Dolphin build plus an SD card image (`Dolphin/User/Wii/SD.raw`) holding the mod, launched
  through its launcher (`.elf` / `.dol`); updating means replacing the build and the SD image together, and both players need the same
  build (community guides: https://smashladder.com/guides/view/27jj/project-m/project-v2-netplay-guide). **[?]** No official
  description of a delta updater was found.
- Ryujinx / yuzu: mods are folders per title (`mods/contents/<title id>/<mod>/romfs|exefs`, yuzu `load/<title id>/<mod>/`), each one a
  layered replacement, switched per game (https://yuzu-mirror.github.io/help/feature/game-modding; Ryujinx's DLC and mods guide mirror:
  https://www.mintlify.com/yakushabb/mirror-ryujinx/user-guide/dlc-and-mods). Applied at the game's start. This is the same model as
  Cemu's graphic packs: a modpack is a set of folders the emulator lays over the game's own files.
- Taken from them: the host is the authority for what the session uses (Dolphin); the emulator updates itself / the mod folders so the
  players don't copy files by hand (Slippi); what differs is shown by name before anything is played (Dolphin's checks, this fork's
  0236 room check); the game's own files (the Nintendo exe) are never distributed, only the mod's changes (all of them).

## 2. Design

### 2.1 What is synced

- The **modpack**: every graphic pack active for Smash 4 that changes the game's memory (`[RAM]`, the Extended Memory pack), code
  (patches) or files (`content/`, `aoc/`, `code/` folders), with its presets. A pack that only changes how the game looks (a resolution
  pack, shaders, texture rules with no replacement files) stays each player's own and is never sent or switched.
- The **exe**: the file Cemu runs (a plain folder title's `code/cross_f.rpx`, the update's before the base's; or a pack's `code/`).
  Never sent whole: a delta against the exe the other PC has (the vanilla v288 exe or an older modpack exe), verified before (its base's
  SHA-256) and after (the result's). With no close enough base the host's PC says which exe the player needs first, and sends nothing.
- A **manifest** (`Smash4ModSync::Manifest`): per pack its name (Cemu's tree path), folder, presets, flags and every file's path, size and
  SHA-256; the exe's name, size and SHA-256. Its **digest** (only the active packs, paths lowercased, not where the folders are) is what
  "the same modpack" means; it goes in 0236's `'V'` as `~msd` (information: never compared by older builds).

### 2.2 Two ways to share, one apply path

1. **In a room** (With Friends; 2 PCs and 0237's 3 - 4): when 0236's room check finds this PC's `exe`, `files`, `mem2`, `gpacks` or `~msd`
   differ from the room host's and the host's `'V'` says `modsync=1`, the guest sends its **state** (`Smash4ModSync::State`: its manifest,
   the packs it has installed, a block signature of its exe's inflated image and of each big file) to the host. The host makes an update
   from it and **offers** it; the guest's window opens: who it is from, files written / removed, whether the exe changes, the download's
   size, Download and install / Not now. Accepted, it downloads between matches, is checked and staged; Restart Smash 4 now restarts Cemu
   on the game and applies it before the game loads. In a room of 3 - 4 the host serves each guest that asks (one endpoint per guest
   connection); guests never offer anything (the host is authoritative).
2. **Outside netplay** (Discord): the same files by hand. The player exports their state (Tools > Smash 4 modpack > Export my state, a
   `.s4state` of a few hundred KB), sends it; the host makes an update for it (Make an update for a friend, `.s4mu`), sends it back; the
   player imports it (checked and staged) and restarts. For a release posted to everyone, the host can make one update from a copy of
   the previous release (`smash4_modsync export --old-packs DIR --old-exe FILE`): every PC that has that release can apply it.

Both end in the same `Stage` (every check, every file built in a staging folder) and the same apply at Cemu's next start (`Commit`).

### 2.3 The update file (`.s4mu`)

`S4MU` + version + header length, then a text header (the host's name, the summary, one line per file operation: put (whole) / delta
(rsync-style against the guest's copy) / rpx (a delta over the inflated image plus the section layout) / del, pack switches, new packs'
folders, the base exe's hash, then the whole target manifest), then the payload. Rules: deltas only for what differs; an RPX (`.rpx` /
`.rpl`) is never sent whole; a big file (1 MiB or more) is a delta when the guest has a copy and the delta is under 80 % of the file;
an exe delta that sends more than 25 % of the exe as literal bytes is refused (`EXE_LITERAL_MAX`). The update is deterministic for a
given state (same bytes, same id), so a cut transfer resumes into the same file.

### 2.4 Safety

- **Paths**: every path in an update is relative, `/`-separated, no `..`, no `.`, no empty part, no drive or `:`, no backslash, no control
  or `<>"|?*` characters, no Windows device names (`con`, `nul`, `com1`...), no trailing space or dot, at most 400 bytes
  (`CheckRelPath`). Every write goes through `Confined(graphicPacks, folder/path)`: each existing part checked with `symlink_status`
  (a link or junction anywhere refuses), the result canonicalised and checked to be inside the graphicPacks folder. The exe's write
  goes only to the exe file Cemu ran (a plain `.rpx`, not a link). Nothing else is ever written but Cemu's own `smash4_modsync` folder.
- **Sizes**: at most 4 GiB a file, 24 GiB an update, 200 000 files; free disk space checked before staging (what it writes + 256 MiB).
- **Hashes**: each downloaded MiB checked against the offer's index (bad blocks fetched again), the whole file's SHA-256 against the
  offer, every file the stage builds against the target manifest's SHA-256, every delta's base against the hash it was made for.
- **Atomic apply with one backup**: `Stage` writes everything into `smash4_modsync/stage` and a plan (`pending.txt`); the apply (Cemu's
  start) writes a journal first, then for each file moves the old one to `backup.new/` and the new one into place, journaling each step;
  then the settings' pack switches; then the old backup goes and `backup.new` becomes `backup` with its undo plan. A crash or power cut
  mid-apply: the next start's `Recover` puts every moved file back from the journal. **Undo** (Tools > Undo the last update) applies the
  backup's plan at the next start (and an undo can be undone the same way).
- **One apply at a time** (0247, section 5): the workspace's lock (`smash4_modsync/apply.lock`, an OS lock let go when its process ends)
  is held by whatever stages, applies, recovers or undoes; a journal is rolled back only by a process that holds it (so only one whose
  apply died); a second Cemu's start waits for the lock, then reads the settings again. The journal ends with a `commit` line once every
  step and switch is done: an interruption after it is finished, never rolled back.
- **The check before the game** (0247): after an apply, Cemu's start compares the packs on for the title (with their presets), every
  file and the exe with the host's manifest (`verify.txt`) before any game starts; pack switches alone are switched again; anything else
  holds the game with what differs, and offers Undo / Start anyway / Don't start.
- **Consent**: nothing is downloaded or staged without the player's Download and install (in a room) or Import (by hand); the dialog
  names who it is from, the size, the files and whether the exe changes.
- **Never while a match runs**: no file of the game changes while Cemu runs a game; the apply is at Cemu's start. The transfer stops
  asking and serving while a battle session or the room match's mark is on, on either PC (the busy one answers `'X'` busy).

### 2.5 The transfer (Mux channel `CH_SYNC`)

The room's one iroh connection carries unreliable datagrams with a one-byte channel tag (`Smash4Net::Mux`). 0242 adds channel 5,
`CH_SYNC` (an older build counts its datagrams as not its own and drops them; the room's `'V'` says who has it). On it a pull protocol
(`Smash4ModSync::Endpoint`): the guest asks (`'Q'`: its state's id, size and index), the host pulls the state (`'G'` chunk requests, `'D'`
1 KiB chunks), builds the update on a worker thread (`'P'` progress), offers it (`'O'`) or says why not (`'U'`); the guest answers (`'A'`)
and pulls the update the same way. Each pull keeps a window of outstanding chunks (AIMD: grows by a quarter per half window received,
halves on a timeout), retransmits after 2 x RTT + 50 ms, has no fixed speed cap since 0248 (`CEMU_SMASH4_MODSYNC_RATE`, KiB/s, sets one; 0242 - 0247 capped at 2 MiB/s: section 6.1), saves a
bitmap of received chunks every second beside a part file (a restart of either Cemu resumes: the same state gives the same update id,
and an update accepted once is taken up again without asking). It runs on its own thread (5 ms while a transfer runs, 50 ms otherwise),
never on the emulation thread; nothing is sent during a match.

### 2.6 After the apply

Cemu restarts on the game (`-t <title id>`), applies the update before the packs load, writes `smash4_modsync/history.log` and a log
line. Both PCs then match: the host's PC never changed, the guest's files are the host's. The guest joins the room again; 0236's check
runs again and finds nothing to refuse (its `~msd` equals the host's). Since 0249 / 0250 the restart is automatic between matches and
the restarted game goes straight to the Online menu and offers the host's room again (section 6).

## 3. What was built

- **0241** (`smash4-modsync-core`): `src/Cafe/Smash4/Smash4ModSync.{h,cpp}` (SHA-256, the path checks, manifests and their diff, the
  hash cache, rsync-style signatures and deltas, the RPX expansion / rebuild with level detection, states, the update file, Stage /
  Commit / Recover / Undo with the journal, the transfer endpoint); `Smash4ModSyncCli.cpp` and the `smash4_modsync` tool (manifest,
  state, export from a state or from an old release, inspect, import, diff); CMake targets.
- **0242** (`smash4-modsync-room`): `Smash4Net.h` `CH_SYNC` (`CH_COUNT` 6); `Smash4ModSyncCemu.{h,cpp}` (the title's Env from Cemu's packs
  and title, env.txt, the apply at Cemu's start with the settings' pack switches, the waiting for the old Cemu, the restart, the
  window's bridge and tools); `CafeSystem.cpp` (the Env at the title's start, the exe's file); `main.cpp` (wait, apply before
  `LoadAll`); `Smash4ModSync.inl` in the probe (the room endpoints: a guest's on its host connection, the host's on each admitted guest
  connection; the trigger from 0236's `'V'`; `modsync=1` / `~msd` in `'V'`; paused during matches; on-screen lines; the summary line);
  `Smash4ModSyncWindow.{h,cpp}` and the Tools menu item; `rollback_store_test.cpp` links the sync (its Cemu side stubbed).
- Tests: `cemu/tests/modsync_test.cpp` + `run_modsync_test.sh` (SHA-256 vectors; every bad path kind and a symlinked folder refused;
  manifests compared, round-tripped, the digest blind to the folder's place; deltas round-tripped; a made-up RPX with zlib sections at
  two levels expanded, rebuilt byte for byte, its inflated delta far smaller; update -> stage -> apply -> the guest's digest the host's,
  undo, redo; an update for an old release; an exe with no close base refused, nothing sent whole; an update for other files refused at
  stage with nothing changed; hand-made updates with `..`, absolute, backslash, drive and symlink paths refused, nothing outside written;
  an apply killed mid-swap and recovered; the transfer over a 15 % lossy reordering wire with a pause during a "match"; a transfer cut at
  half and resumed by new endpoints (nothing asked again, the chunks already here not fetched again); two processes over UDP, through
  Smash4Net's Mux on `CH_SYNC` when built with GekkoNet).

## 4. Open

- **[?]** The window, the Tools menu, the restart and the settings' pack switches are not built here (no Windows / wxWidgets build):
  they need the Actions build and a test on the user's PCs (two PCs in a room, one with an older modpack copy).
- **[?]** The room's reconnect after the guest's restart: 0250 opens With Friends and shows the game's own Join popup on the host's row
  (section 6.3); Yes is the list's own Join. Not built here: it needs a test in game.
- **[?]** A modpack exe kept inside a `.wua` title can't be updated (said in words); the player needs a plain folder install.
- **[?]** The first hashing of a big modpack (several GB) takes a while (the hash cache makes later runs fast); it runs on the sync's
  thread at the game's start.

## 5. 0247: the guest that loaded forever after an update

The user: "it seems like the auto-updater puts the guest's smash 4 into infinite loading after finishing the install". The guest's
`history.log` (two lines): the update **applied** (4157 files, 1 graphic pack switch, the exe changed) at 14:07:47, then at 14:07:59 "an
update's apply was interrupted ...: **3672 step(s) undone**, every file put back as it was". Its next Cemu log: the host's new exe
(RPX hash c8e75105) with the files put back: a new exe on old data, which the game can't load. (Its graphic packs in that run were the
player's own changes after the hang, not a lost switch.)

- **[E]** Why two lines 12 s apart: an apply removes its journal before it writes "applied", and only a journal makes a start roll back;
  so a **second Cemu** read the journal while the first was still applying (the user's restarted Cemu shows no window until its apply has
  ended, so starting Cemu again looks like the natural thing to do) and rolled back what it read: 3671 journaled steps, under the running
  apply. The plan's last step is the exe, after every file: it wasn't in what the second Cemu read, so it stayed the host's. Reproduced
  with 0242's code (a child process applying 4000 files, the parent's start in the middle): "applied", then "interrupted: 1475 step(s)
  undone, every file put back", the exe the host's, the files partly the old ones.
- **[E]** 0242's start had no lock and no mark of a finished apply; its roll-back looked only at the steps up to the last "done" and
  said "every file put back" whatever happened; a switch saved to the settings but not yet journaled wasn't put back.

What 0247 does (`Smash4ModSync.h` / `.cpp`, `Smash4ModSyncCemu.cpp`, `main.cpp`, the wx side):

- `ApplyLock`: Stage, Commit, Recover and Undo take `smash4_modsync/apply.lock` (Windows: the file opened with no sharing; else `flock`;
  the system lets go of it when the process ends, so a killed Cemu never leaves it held; re-entered only by the thread holding it). A
  journal is never touched by a process that can't take it ("a journal is there but another Cemu is applying an update ... (left alone)").
- `StartApply` (Cemu's start): the lock (waiting for another Cemu's apply, at most 30 minutes; then the settings read again, since that
  Cemu switched packs), then Recover / undo / Commit, then the settings saved, all before the lock goes.
- The journal: each switch's state before it (`switching N`), `commit` once everything is done (a start that finds it only finishes the
  tidy-up), `undone N` per step the roll-back put back (a second try never moves a file twice); the roll-back looks at every step's own
  files and says what it did ("N file(s) put back, M new file(s) taken out, the exe put back / untouched"); what it couldn't put back keeps
  the journal for the next start. The settings are saved at each switch (`SwitchInSettings`); the restarted Cemu waits up to 60 s for the
  old one (was 20).
- The check: Stage writes the host's manifest beside the plan (`target.txt`), the commit keeps it (`verify.txt`); Cemu's start, right after
  the graphic packs load and before any game, builds this PC's set-up as Cemu will load it (the packs enabled for the title with their
  presets, every file, the exe the plan wrote) and compares (`VerifyState`). Only pack switches or presets off: switched as the host's
  (`SwitchesFor`), the packs read again, checked again. Anything else: `history.log` "the check after the update FAILED (the game held)",
  and a `-t` / `-g` launch or a launch from the game list asks "Undo the update" (done there and then; no game runs), "Start anyway",
  "Don't start". Passed: "checked after the update" in `history.log`, `verify.txt` gone.

Also checked (not the cause): the exe's place (the update's `code/cross_f.rpx` on both PCs, the plan writes the file Cemu ran); the
restart's `-t <title id>`; the exe rebuilt byte for byte (Stage checks each built file's SHA-256; the check now hashes the exe in place);
the hot reload folder (0245 / 0246: a PC whose folder gave the game files never asks the host). Open: the update title's own
`content/patch` folder isn't part of the modpack (only graphic packs are), so a host whose mod files live there (not in a pack) can't
send them; the room check's `files` key still differs then and says so.

### 5.1 After the hand fix: "It still desynced and said there were differing files"

Both PCs' Save logs (the same build, exe and packs): the guest's `/vol/content/patch` had 51 fewer files, all in the `Edit` pack (the hand
copy was older than the host's folder), in the five folders the match's refusal named (`data/model/enemy/bubble`,
`data/stage/end/RulesTest`, `data/stage/end/SR_Field`, `data/stage/melee/RulesTest`, `data/stage/melee/SR_Field`). The match was
refused at battle frame 1 for them (seen as a desync). The sync **had** made exactly that update (the host's log: "51 files to write
(60 KB once written), 0 to remove, the exe stays as it is"), offered to the guest; once declined, once not answered: its one 10 s message
went by and the room battle started 27 s later.

What the room check's `files` covers (0147 / 0236): `/vol/content/patch` as Cemu loads it: the base title's `content/patch` (if it has
one), the update's over it, the graphic packs' content replacement over both; the regions' `data(..)` folders are information only, so
is the rest of `/vol/content` (the base's own files: paths and sizes), and so is the code folder's other files. The sync carries the
packs that change the game's memory, code or files, and the exe: so it can make `files` agree when the difference is in a pack (as here);
a difference in the update's own `content/patch` (a mod installed there, not in a pack) is outside it (the host then says "nothing to
send: what differs is outside them"). A different base dump doesn't count when its `content/patch` is empty (the update's exe runs: the
base exes differed already when netplay worked on 12-13).

0247 for it: the offer says where it writes (`UpdateSummary::where`: each pack's folders as the room check names them, the most files
first: "Edit: data/stage/end/SR_Field (14), ..."), on screen with the offer, repeated every 20 s outside matches until it's answered, and
in the window; the room check's message, with the sync on both PCs, says the host's update fixes it. Also: the room check's countdown key
is the control frame as set, not as 0201's G1 moves it for a room battle's session (a false "countdown: here free:277, there free:221").

## 6. 0248 - 0250: no speed cap, the automatic restart, the boot to the Online menu and the rejoin

The user: "If possible for the auto-updater, please make it so the player get their game auto restarted afterwards and it skips to the
online menu rather than the title scren after loading"; "Why is the default download speed cap 2mb/s on the auto updater?" ... "Remove
the cap"; "Also make the guest get the prompt to rejoin the host's room automatically". Markers as in part 1.

### 6.1 0248 (`smash4-modsync-no-rate-cap`): no fixed speed cap

- **[E]** Why there was one: 0242 set `Endpoint::Options::maxBytesPerSec` to 2 MiB/s in the probe's options (`MsOptions`, the core's
  default 8 MiB/s) as a guess at "don't flood the room's connection while the room is idle"; nothing measured it. The pull's own control
  already does that job: an AIMD window of outstanding 1 KiB chunk requests (from 32, x1.25 + 1 per half window received, halved on a
  timeout, 8 - 512), a retransmit after 2 x RTT + 50 ms (100 - 3000 ms), and no sending at all while a match runs on either PC.
- What 0248 does: the default is no cap (`maxBytesPerSec = 0`, in the core and in `MsOptions`); `CEMU_SMASH4_MODSYNC_RATE` (KiB/s, 64 or
  more) still sets one. With no cap, `Endpoint::Tick` gives the pull a whole window's asks each tick (its budget is `CHUNK x windowMax x 2`)
  so the window alone bounds what is in flight. Checked for limits **[E]**: nothing divides by the rate or sizes a buffer from it (the
  budget was its only reader); the window's ceiling stays 512 chunks (512 KiB in flight at most: memory and the socket's queue bounded;
  the test's wire never held more than 512 datagrams one way); the 5 ms worker tick isn't the bottleneck on a real link: with a 512 KiB
  window the speed is about 512 KiB / RTT (about 10 MiB/s at 50 ms, 50 MiB/s at 10 ms), and the loopback runs 45 MiB/s at a 5 ms tick.
- Measured here (`modsync_test`, `TestSpeed`, in-memory wire, one host and one guest endpoint, 4 - 24 MiB per run) **[E]**: no cap, 5 ms tick 44.8 -
  47.2 MiB/s; no cap, 1 ms tick 82.8 - 86.3 MiB/s; no cap with 15 % of the datagrams lost and reordered, 3.0 - 3.4 MiB/s (the window halves
  at each timeout: the loss, not a cap, is the limit); a 1 MiB/s cap: 1.0 MiB/s. The 15 % lossy transfer, the cut-and-resume and the two
  processes over UDP all pass uncapped.
- **[?]** A real room's speed (its RTT, the relay when iroh can't connect directly) needs a test in game; the download still pauses
  during matches.

### 6.2 0249 (`smash4-modsync-auto-restart`): the restart by itself, between matches

- `Smash4ModSync::AutoRestart` (Cemu-free, tested): a room update staged -> once no match runs on this PC and none has for 3 s (back in
  the menus) a 5 s countdown -> the restart (once). A match starting during the countdown stops it (it starts again after that match);
  Cancel: no restart for that update (it stays staged: Restart Smash 4 now, or the next start); a new update from the host starts over;
  nothing staged (applied or undone elsewhere): idle.
- The probe's sync thread ticks it (`MsAutoTick`, every pass): "a match runs" is 0242's busy (the battle session or the room match's
  mark) or, since 0250, the last scene asked for being a battle's (`MeleeScene`, `FieldSmashScene`, `WorldSmashScene`: any mode). On screen:
  "Update ready: Smash 4 restarts to install it once this match is over", "Update ready: restarting Smash 4 in 5 s to install it (Cancel:
  Cemu's Smash 4 modpack window)", "Restart cancelled: ...", "Restarting Smash 4 to install the update...". The window opens by itself when
  the countdown starts, shows the seconds and a **Cancel the restart** button; at 0 it does what Restart Smash 4 now does (the new Cemu with
  `-t <title id>`, the apply before the packs load, 0247's lock, then this Cemu closed normally, its logs written). Only an update the room
  host sent restarts by itself; an import by hand keeps the button. `CEMU_SMASH4_MODSYNC_RESTART=ask`: the button only (0242's way).
- The boot marker (`smash4_modsync/boot_online.txt`, written just before the new Cemu starts, for a room update): the old Cemu's pid, the
  time, the host's player name (as the room showed it: one line, at most 64 bytes, no control characters) and the made-up principal id of
  its Friend Code (`Smash4Friends::PidOfCode`, the id the room and the With Friends list already use); nothing else (no account or Windows
  user name). The new Cemu's start (`WaitForOldCemu`) reads it and removes it whatever it holds: it counts only when its pid is the
  `CEMU_SMASH4_MODSYNC_WAITPID` this Cemu was given and it is at most 10 minutes old; a Cemu started by hand drops it. So it is one-shot:
  the next normal start shows the title.
- Logs: the old Cemu's `log.txt` is kept as `cemu_log_before_restart.txt` (a session file: the next game start moves it to
  `smash4_logs/sessions/` with the probe's logs, and Save logs carries it); every step is a line in Cemu's log and the probe's.
- Tested here (`modsync_test`: `TestAutoRestart`, `TestBootMarker`) **[E]**: staged between matches -> settle, countdown, one Fire;
  staged during a 10-minute match -> nothing until it ends; a rematch before the settle and a match in the countdown -> back to waiting,
  never a Fire during a match; Cancel in each state, the update kept, a new update offered again; the marker one-shot, its pid, a start by
  hand, another Cemu's, a stale one, damaged ones (all removed), the name cut to one line. **[?]** The window's countdown and Cancel (wx)
  need the Actions build.
- 0260 (section 7): no settle and no countdown by default any more; `CEMU_SMASH4_MODSYNC_RESTART_DELAY` brings the countdown back.

### 6.3 0250 (`smash4-modsync-boot-online`): the title skipped to the Online menu, the host's room offered again

All in the probe (`Smash4BootOnline.inl`), placed only when this start took the marker; the game's exe is not changed (its words are
patched in memory, as every probe hook; cross_f.rpx stays the synced, rollback-checked file). Every word read in cross_f v288 and the
user's Dark Sigma exe (the same, none at a relocation; `tools/rollback/check_gameplay_sites.py`'s 0250 sites: 113, all as read in both);
each group all or none.

- **T** `0x0224B1A8 cmplwi r3, 6` **[E]**: TitleSequenceScene's dispatcher (`0x0224B16C`, its vt word `0x1003616C`) switches on its state
  stack's top: 0 / 1 the title (TitleViewTitleScene), 2 the tutorial movie, 3 the demo battle, 4 the news check, 5 the info, 6 the
  title's end (`0x0224B3D8`: the menu save, the menus' cursors reset, then MenuSequenceScene pushed). Armed, the first 0 / 1 is made 6:
  the game's own end of the title, as after A on it. Safe because the boot checks all come before the title: BootSequenceScene (save
  data, SD card, DLC, costumes, the network notice) pushes TitleSequenceScene only at its end (`0x02028CD4`); and the menus are reached
  through MenuSequenceScene as usual. Once: B from the main menu shows the title.
- **P** `0x029AD4AC lwz r11, 0x138(r30)` **[E]**: MenuButtonSequenceScene's update (`0x029AD320`), after the page's own update, before
  the page's result goes to the dispatcher `0x0218AAA0`. When the wanted page has been idle 20 frames (no result, its button controller's
  state 3, not decided, the screen fade not going out), the press of the button whose result is wanted becomes the controller's own
  decision (its cursor on the button, A, pressed, decided, the decided state `0x0299FB8C`). The next frame the page's own code takes it as
  a player's press: the main menu's **Online** (result 4: the key 9, WifiViewTopScene and the login; 0157's ENTRY=online takes it as it
  takes a player's press). `CEMU_SMASH4_MODSYNC_BOOT=menu`: the main menu with Online selected instead (the cursor stored with
  `0x029ABBE8`, the page started again with `0x029AB9B8`, 0214's way); `=title`: nothing.
- **The rejoin** (only in the friends' rooms' mode, normal play): at the Online menu the host is looked for in the friends' presences
  (`RbFrFriends`, up to 20 s): a room with space (its invite code): "Update installed: opening With Friends to rejoin *Host*'s room",
  then the same presses: the Online menu's With Friends (result 3 -> page 3), page 3's result 3 (the key 0xE -> the root's state 0x30 ->
  menu mode 0x17, MeleeFriendSequenceScene: the room's own). Not online / no room / full: "Update installed. *Host* isn't online any more
  / has left the room / 's room is full now: you're at the Online menu", and nothing more. A room whose match is under way can't be seen
  in the presence: 0237's Join waits for its match to end and says so.
- **L** `0x022958C8 or. r12, r20, r18` **[E]**: WifiViewFriendListScene's state 2 (the list waiting for a press), after its own input
  checks. With the host's row in the list's friends (NETROOM's, status 0 / 1) and the list focused (else the game's own `0x02294A58`
  once), A is made pressed on the host's row (the list's row index for that frame, put back after): the game's own **Join popup** for
  that friend is the prompt ("Update installed. Rejoin *Host*'s room? Yes: Rejoin, No: Not now" on screen beside it). Yes is the list's own
  Join (0223's: the kind 5 Join -> RbFrJoin with the host's invite code), the room check (0236) as for any Join; No leaves the guest on
  the list. Once.
- Each step gives up after 60 s without its page (the player went elsewhere): nothing pressed after that. Logs: every step in the probe's
  log and Cemu's (`[sync] 0250: ...`), a summary line.
- Tested here **[E]**: `cemu/tests/boot_online_exe_test.py` runs the game's own code in unicorn on both exes: the dispatcher unhooked
  (TitleViewTitleScene) and with T's r3 = 6 (the menu save, the cursors' reset, MenuSequenceScene pushed), then the title again; the page
  update with P's controller (Online: result 4, the fade out, the cursor stored; With Friends: result 3, the buttons out; idle: nothing;
  a fade going out: waits), the controller's update keeping the decision; the routes (page 0 result 4 -> key 9, page 2 result 3 -> page 3,
  page 3 result 3 -> key 0xE); the list with L's registers (the host's row: the state 0xC, the Join popup's; status 2, no A, a row past
  the list: not). `rollback_store_test`'s `TestBootOnline0250`: no marker, nothing placed; a title word not as read: the title kept, the
  menu's press placed; one-shot; the three hooks' displaced words (the cmplwi's cr0, the lwz, the or.); the presses after 20 idle frames,
  not while the fade goes out; the host's room found -> With Friends -> page 3 -> the list's row (focused first, the cursor put back
  after); the host gone / in no room / full -> the Online menu, no press; BOOT=menu / title, REJOIN=off; the battle scenes.
- **[?]** In game: the main menu's buttons sliding out after the automatic press (no press animation is played: the decision is made,
  not the press's 0x0299F9F4 path); a popup over the main menu or the Online menu at that moment (a news / notice popup would be pressed
  through); the login's time before the Online menu; the presence of the host arriving within 20 s; the list's focus call; the row's
  highlight while the popup shows (the row index is the host's for those frames). Whether the title screen's own press sets anything
  the menus use later (the title's view scene isn't run at all: its press, sound and BGM): nothing of it is read by the title's end,
  which only saves and resets the menus' cursors **[I]**; needs a look in game.

## 7. 0260 (`smash4-modsync-restart-no-wait`): the restart without a wait

The user: "Also can you remove the delay on the auto-updater's restart?" Markers as in part 1.

- **[E]** The waits 0249 - 0258 put on the way from "the update is staged" to "the new Cemu applies it" (read on the 0258 tree):

| wait | where | before | 0260 |
|---|---|---|---|
| no match on this PC for 3 s ("back in the menus") | `Smash4ModSync.h`, `AutoRestart::Options::settleMs` | 3000 ms | 0 |
| the countdown on screen and in the window | `AutoRestart::Options::countdownMs` | 5000 ms | 0 (`CEMU_SMASH4_MODSYNC_RESTART_DELAY` seconds) |
| the window taking the fire | `Smash4ModSyncWindow::Poll` on MainWindow's timer (`m_timer->Start(500)`) | up to 500 ms | at once: `SetAutoFireHook` -> `wxTheApp->CallAfter` |
| the new Cemu waiting for the old one's exit | `Smash4ModSyncCemu::WaitForOldCemu` | Windows: the process handle (at once); else a 100 ms poll | Windows unchanged; else a 10 ms poll (60 s bound kept) |
| 0247's lock (a second Cemu applying) | `ApplyLock::Wait` | a 100 ms poll | a 10 ms poll (only when two Cemus apply at once) |
| the sync thread's pass | `Smash4ModSync.inl`, `MsInstall`'s thread loop | 5 ms (a transfer, a host) / 50 ms | unchanged (the match's end seen within 50 ms on a guest; not made faster during matches, to keep the thread quiet beside the rollback) |

- Kept, because they guard the apply: the old Cemu's exit before the new one reads the settings (its settings saved, the game's files
  closed; 60 s at most, then it applies anyway as 0247 says), 0247's lock, 0252's friends service closed before the new Cemu starts
  (its endpoint's close at most 0.4 s plus 0.1 s for its runtime, `tools/iroh_spike/src/friends.rs` `Friends::close`), and the old
  Cemu's own shutdown (`MainWindow::OnClose`: its settings, the game stopped). Cemu's own updater's `HandlePostUpdate` (1 s retries) is
  only for Cemu's own update residue, not this path.
- What happens now: the host's update downloaded and checked -> staged -> no match on this PC: the restart on that same sync pass (the
  line "Restarting Smash 4 to install the update" on screen while Cemu closes; nothing waits for it). Staged while a match runs (0242's
  busy: the battle session or the room match's mark; 0250's battle scenes, so Sudden Death's new session is still the match): "Update
  ready: Smash 4 restarts to install it once this match is over", then the restart on the first pass after it has ended (the results'
  scene asked for, the session over). Cancel stays in the modpack window until then (the window still opens by itself only for a
  countdown, never mid-match).
- "A match runs" covers its whole start too (0249's 3 s settle had covered the moments between the start's steps): in a room
  (`MsSnapshot`'s `inRoom`: 0183's room link up and together, or 0237's room of N) the With Friends sequence's phase (`s_fp6Phase`, read at
  its dispatch 0x02179644 each frame) 5 (the stage select), 7 (the waiting stage: the host's 'S' at its states 7 / 8, the agreement), 8
  (the all-ready gate 0x029EF2A8) or 9 (the battle: the mark's wait for the agreement at its enter, 0145's hold, 0258's room sync, the
  session's set-up, the battle and its results); on any PC the scenes StageSelectScene, StageSelectCommunityScene and PracticeScene
  (`BoBeforeBattle`, beside 0250's battle scenes). Phase 4 (back at the select: a start abandoned), 6 (the rules), 0xA (after the battle)
  or the room gone: the restart. Every signal is the probe's own; nothing new is read from the game. `CEMU_SMASH4_MODSYNC_RESTART=ask`: the button only, as before. `CEMU_SMASH4_MODSYNC_RESTART_DELAY=5`: 0249's
  5 s on screen with Cancel again (no 3 s settle); whole seconds, at most 600; anything else is 0.
- Tested here (gcc, Linux) **[E]**: `modsync_test` TestAutoRestart0260 and `rollback_store_test` TestAutoRestart0260 (cemu/README.md's 0260
  section lists the cases). **[?]** The window's hook (wx) only compiles in the Actions build; the restart's time in game (the old Cemu's
  shutdown, the new one's boot and apply) is not measured.
