# Phone logger: record how the game uses the phone

Two tools that record everything the hook can see about the player's phone, so one play session answers
the open phone questions that static analysis could not. **Nothing here has run in the game yet**: it is
built and unit-tested, and the first session will show what works.

| Part | Where | What it logs |
|---|---|---|
| **Native call tracer** (in the hook core) | `src/games/gta6/vi_native_trace*.{h,cpp}`, turned on by `<game>\shvi\native_trace.txt` | Every distinct call the game's own scripts make to the natives you list: which program called, from which code offset, with which arguments (and the text or bytes behind pointer arguments, before and after the call), and what it returned. Plus every file the process opens for writing. |
| **phone_logger plugin** | `samples/phone_logger/phone_logger.cpp` → `<game>\shvi\plugins\phone_logger.asi` | The phone task going up and down, control presses, the photo count, which script programs start and stop, diffs of their statics, and key-driven probes of the unknown natives and of the photo pipeline. |
| **Decoder** | `tools/phone_logger/decode.py` | Names every known hash in the logs and writes one report with a merged timeline. |

## Which gap each part closes

The gaps are the ones in the research doc's "Gaps you can close by running the game" table.

| # | Gap | Answered by |
|---|---|---|
| 1 | Which script programs run the phone | Tracer: the `program` column of every UI native call. Plugin: `program ... started/stopped` lines for every program the hook saw link. |
| 2 | What the 4 unnamed `snapmatic` natives do | Tracer: the game's own calls to `_0xB256518B77DAB261`, `_0xDBAB40D05DCF1C47`, `_0x7DA0B9A687078D28`, `_0x0AEFBBF666EBA88C`, with arguments, results and the moment (compare with your MARKs). Plugin F7: calls the three BOOL ones with phone hashes. |
| 3 | A clean "photo taken" signal | Tracer: `EVENTS_UI_*` calls with their hashes and the event data written to the out buffer. Plugin: `input_viewfinder_take_photo` presses, photo count changes, optional UI event polling. |
| 4 | Where the game saves photos | Tracer: `FILE_WRITE_OPEN` lines (an `NtCreateFile` detour). Plugin F8: a full high-quality photo capture, so a write appears right after it. |
| 5 | Real names and arguments for UI natives | Tracer: the whole UI block (0x044BB000 to 0x044CF000) plus the photo natives, every distinct call shape. This is the generic tracer the research doc asked for: any native in the table can be traced by name, prefix, RVA or range. |
| 6 | The phone's data tree | Tracer: `_DATABINDING_*` calls with the strings behind their pointer arguments, while apps open. |
| 7 | Phone state in script memory | Plugin: statics snapshots of every running program, diffed when the phone goes up or down and on F6 (`phone_logger_statics.log`, raw dumps in `phone_logger_dumps\`). |
| 8 | Where the phone sits on screen | Tracer: the game's calls to `_0x2E5604C482904422` and `_0x4FB74118B6329EAD` (position / render id candidates) with their out buffers. Plugin F7: calls them with a buffer. |

## Install

1. Build (`cmake -S . -B build -A x64 && cmake --build build --config Release`, then
   `cmake --install build --config Release --prefix dist`). That gives a new `dist\game\shvi\shvi_core.dll`
   (the tracer lives in the core, so **replace the old core**), `dist\game\shvi\plugins\phone_logger.asi` and
   `dist\game\shvi\phone_logger\native_trace.txt`.
2. Copy into the game folder:
   - `shvi\shvi_core.dll` (new one), `shvi\plugins\phone_logger.asi`;
   - `nativedb\db\1794606036\native_table_full.json` as `shvi\natives\1794606036.json`. **The full table is
     required**: the default one has none of the phone natives, so the tracer would hook nothing and the
     plugin's calls would return zeros. Both logs say so if it is missing.
   - `shvi\phone_logger\native_trace.txt` as `shvi\native_trace.txt` (this turns the tracer on).
3. Optional: `shvi\native_census.on` (an empty file) also writes every native call site of every program to
   `shvi\native_census.tsv`, which lists call sites to match against the tracer's `pc` values.
4. Start the game the usual way (README, "Run it") and load story mode.

The trainer can stay installed. phone_logger uses F5 to F8; the trainer uses F4.

## A session that answers the most

Each step below is one MARK (F5), so the logs can be lined up afterwards. Wait a second or two between steps.

1. Load story mode. Press **F5** (mark 1).
2. Open the phone. Press F5. Close it. Press F5.
3. Open the phone, open the **camera**, take **one photo** with the game's own button, close the camera. Press
   F5 after each of those actions.
4. Open the **gallery**, open that photo, open its action sheet (the menu), back out. F5 after each.
5. Open the social media app and the text messenger once each. F5.
6. With the phone down, press **F8** (photo test). Wait about 15 seconds until the log says `photo test: done`.
7. Press **F7** (probe). Watch whether anything on screen changes and note it.
8. Press **F6** with the phone up and again with it down (statics snapshots with raw dumps).
9. Quit, then zip these files from `<game>\shvi\` and share them: `shvi.log`, `native_trace.log`,
   `phone_logger.log`, `phone_logger_statics.log`, `phone_logger_dumps\`, and `native_census.tsv` if you made it.

If the game hangs or crashes with the tracer on, delete `shvi\native_trace.txt` (or comment out the
`range` line in it, which accounts for most of its ~690 hooks) and tell us the last lines of `native_trace.log`.

### Second session

Once the first trace shows which program hashes are the phone's, and whether the unnamed natives only
query, edit `<game>\shvi\phone_logger.ini` (written on first run):

- `programs = 0x...,0x...` to add program hashes to the statics diffs;
- `poll_unnamed = 1` if `_0xDBAB40D05DCF1C47` / `_0x7DA0B9A687078D28` / `_0x0AEFBBF666EBA88C` look like
  queries ("is this app open?");
- `poll_ui_events = 1` to poll `EVENTS_UI_IS_PENDING` and peek (never pop) the event data for the phone names;
- `probe_action = 1` and `probe_action_hash = snapmatic` to let F7 call the void `_0xB256518B77DAB261`, which
  may open or close an app;
- `hashes = ...` to add names or hashes to the probes, e.g. strings you saw in the trace.

## Reading the logs

All three logs stamp lines with local wall-clock time, so they line up with each other and with your MARKs.

### native_trace.log

```
# ScriptHook VI native trace, build 1794606036, started 2026-12-02 19:04:11.512 (local time)
# tracing _0xB256518B77DAB261 at 0x44CB300
# 688 natives traced (693 selected, 0 id mismatch, 0 outside the image, 5 hook failures)
19:06:02.118  4412  0xC44A10D7  0x1A40  _0xDBAB40D05DCF1C47  0x44CB350  0xb72c255c  0x1
19:06:02.135  4412  0x515F8E76  0x3F2   _DATABINDING_ADD_DATA_INT_BY_HASH  0x44BBF30  0x1f2c0a3e10{"apps.camera"}{...},0x2a,0x1  0x7
19:06:09.870  5120  file  -  FILE_WRITE_OPEN  -  "\??\D:\victory\data\photos\pic_0001.jpg",access=0x40100080,overwrite_if  status=0x0
# 19:06:12.000 calls IS_CONTROL_JUST_PRESSED total 18234 since_last 1532 distinct 85
```

(Illustrative values.) Columns, tab separated:

| Column | Meaning |
|---|---|
| time | local time of the call |
| os_thread | OS thread id |
| program | name hash of the calling script program (`plugin` = a ScriptHook VI plugin's call, `?` = not readable) |
| pc | code offset in that program where the call was made (the call instruction, or just past it; compare with `site` in `native_census.tsv`) |
| native, rva | the native's table name and handler RVA |
| args | one cell per argument, comma separated. `0x..` is the raw 8-byte cell; `(f1.5)` its low half read as a float when that looks plausible; `{"text"}` text found behind a pointer (`u16:` = UTF-16); `{hex}` the bytes behind a pointer before the call and `->{hex}` after it, when the native changed them (an out parameter) |
| returns | the return cells |

A line is written the first time a native sees a given (program, pc, arguments, result, out-bytes)
combination, so a script polling every frame logs once per distinct answer. Each native logs at most
`max_lines` lines (400) and then only counts; the `# ... calls` summaries every 10 s give the totals.

### phone_logger.log

```
19:05:58.002  frame 812   phone task: IS_PED_RUNNING_MOBILE_PHONE_TASK(player, false) = 1, (player, true) = 1
19:05:58.003  frame 812   statics snapshot #3 (phone-up): 41 programs, diff in phone_logger_statics.log
19:05:58.210  frame 824   program cellphone (0xC44A10D7): started
19:06:02.101  frame 1058  control: input_viewfinder_take_photo just pressed
19:06:02.640  frame 1090  local photos: 13
19:06:05.000  frame 1230  ==================== MARK 4 ====================
```

The first lines say how many of the natives it uses are bound (if any are missing, the full table is not
installed) and how many programs it watches. `phone_logger_statics.log` lists, per snapshot, each running
program's 32-bit statics words that changed since its previous snapshot (`+0x1A4: 0x0 -> 0x1`); the raw
snapshots are `phone_logger_dumps\<snapshot>_<program hash>.bin` for diffing in a hex editor.

### The decoder

```sh
python tools/phone_logger/decode.py "<game>\shvi"
```

It writes `phone_report.md` (calling programs ranked, every native with its callers and first calls, file
writes, and one merged timeline of plugin events, first calls and file writes) and
`native_trace.annotated.tsv`, where every value that is a known hash gets its name
(`0xb72c255c=snapmatic`), using `nativedb/db/1794606036/names/script_hashes.tsv` and the strings seen in the
trace itself. Program hashes have no name table, so programs are named only when their hash matches a known
literal; the report ranks them by phone-native calls instead.

## The tracer config

`<game>\shvi\native_trace.txt`, one directive per line, `#` comments:

| Directive | Effect |
|---|---|
| `NAME` | trace the native with this name in the installed table (`IS_PED_RUNNING_MOBILE_PHONE_TASK`, `_0xB256518B77DAB261`) |
| `PREFIX*` | every native whose name starts with PREFIX (`_DATABINDING_*`) |
| `rva 0x44CB300` | the table entry at that RVA |
| `range 0x44BB000 0x44CF000` | every table entry with lo ≤ RVA < hi |
| `exclude NAME` / `exclude PREFIX*` | never trace these (applied last) |
| `max_lines N` | distinct lines per native before it only counts (400) |
| `summary_seconds N` | interval of the call-count summaries (10; 0 = off) |
| `ptr_bytes N` | bytes shown behind a pointer argument (48, at most 128) |
| `file_writes on\|off` | the file-write watch (on) |

The shipped selection (`samples/phone_logger/native_trace.txt`) is the UI block minus blips, the photo
natives, the phone task, controls, the position candidates, and the natives the game's scripts call next to
phone literals. It works for any other system too: trace a range or a namespace prefix and play.

How it works: each selected handler is checked against the table's handler id (a moved function is
skipped, as when binding), then MinHook redirects it to a 17-byte stub that passes the hook's index to one
dispatcher. The dispatcher copies the arguments and pointed-to memory, calls the original handler, reads
the results, and logs. It never changes arguments or results. The caller comes from the script thread in
TLS (`+0x1478`, `vi_script.h` `ThreadView::CurrentProgram`). The stub relies on handlers taking only
`ViNativeContext*` in `rcx`, which is how the VM calls them (case 139).

Costs and risks: every traced call pays for a copy and a hash lookup, plus a lock and a file write when the
call shape is new. With the default selection that should be invisible next to the VIctory layer's own
cost, but it is untested. A handler too short for MinHook is skipped and listed as a hook failure. Reading
memory behind pointer-like arguments is guarded (VirtualQuery and SEH), so a hash that looks like a pointer
cannot crash it.
