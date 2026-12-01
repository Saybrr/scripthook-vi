#!/usr/bin/env python3
"""Turn a phone logger session into something readable (docs/PHONE_LOGGER.md).

Reads, from a game's shvi folder (or any folder you copied them to):
  native_trace.log     the hook's native call tracer (shvi\\native_trace.txt turns it on)
  phone_logger.log     the phone_logger plugin
  shvi.log             the hook's own log ("script linked" lines name every program)

Writes next to them:
  native_trace.annotated.tsv   the trace with every known hash named: 0x4aa67983 -> 0x4aa67983=phone_app_camera
  phone_report.md              per-native summary, calling programs, file writes, and one merged timeline

Usage:
  python tools/phone_logger/decode.py <shvi folder> [--names nativedb/db/1794606036/names] [--out <folder>]
"""
import argparse
import collections
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_NAMES = os.path.normpath(os.path.join(HERE, "..", "..", "nativedb", "db", "1794606036", "names"))


def joaat(s):
    h = 0
    for ch in s.lower().encode("utf-8"):
        h = (h + ch) & 0xFFFFFFFF
        h = (h + (h << 10)) & 0xFFFFFFFF
        h ^= h >> 6
    h = (h + (h << 3)) & 0xFFFFFFFF
    h ^= h >> 11
    h = (h + (h << 15)) & 0xFFFFFFFF
    return h


def load_names(names_dir):
    """value (int) -> name, from script_hashes.tsv (i32 and u64 literals) and the other name tables."""
    names = {}
    path = os.path.join(names_dir, "script_hashes.tsv")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            next(f, None)
            for line in f:
                p = line.rstrip("\n").split("\t")
                if len(p) < 3:
                    continue
                try:
                    names.setdefault(int(p[1], 16), p[2])
                except ValueError:
                    pass
    for table, col in (("weapons.tsv", 1), ("loadouts.tsv", 1), ("vehicle_presets.tsv", 1)):
        path = os.path.join(names_dir, table)
        if not os.path.exists(path):
            continue
        with open(path, encoding="utf-8") as f:
            next(f, None)
            for line in f:
                p = line.rstrip("\n").split("\t")
                try:
                    names.setdefault(int(p[col], 16), p[0])
                except (ValueError, IndexError):
                    pass
    # Names the logger itself uses (program guesses, controls), so they read the same everywhere.
    for n in ("phone", "cellphone", "snapmatic", "cellphone_camera", "camera", "gallery", "phone_app_camera",
              "phone_app_gallery", "input_phone", "input_viewfinder_take_photo", "app_sandbox"):
        names.setdefault(joaat(n), n)
    return names


TRACE_RE = re.compile(r"^(\d\d:\d\d:\d\d\.\d{3})\t(\d+)\t([^\t]*)\t([^\t]*)\t([^\t]*)\t([^\t]*)\t([^\t]*)\t?(.*)$")
CELL_RE = re.compile(r"0x([0-9a-f]+)")


def annotate(text, names):
    def sub(m):
        v = int(m.group(1), 16)
        lo = v & 0xFFFFFFFF
        name = names.get(v) or (names.get(lo) if v >> 32 == 0 and lo > 0xFFFF else None)
        return m.group(0) + ("=" + name if name else "")
    return CELL_RE.sub(sub, text)


def parse_trace(path, names):
    rows, comments = [], []
    if not os.path.exists(path):
        return rows, comments
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if line.startswith("#"):
                comments.append(line)
                continue
            m = TRACE_RE.match(line)
            if not m:
                continue
            t, tid, prog, pc, native, rva, args, ret = m.groups()
            rows.append(dict(time=t, tid=tid, program=prog, pc=pc, native=native, rva=rva, args=args, ret=ret))
    # Strings seen in arguments are often names whose hash appears elsewhere: learn them.
    for r in rows:
        for s in re.findall(r'\{"(?:u16:)?([^"\\]{2,80})"\}', r["args"]):
            names.setdefault(joaat(s), s)
    return rows, comments


def program_name(prog, names):
    if not prog.startswith("0x"):
        return prog
    n = names.get(int(prog, 16))
    return f"{prog} ({n})" if n else prog


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder", help="the game's shvi folder, or a copy of its logs")
    ap.add_argument("--names", default=DEFAULT_NAMES, help="nativedb names folder (script_hashes.tsv)")
    ap.add_argument("--out", default=None, help="where to write the report (default: the input folder)")
    a = ap.parse_args()
    out = a.out or a.folder
    names = load_names(a.names)
    if not names:
        print(f"warning: no names loaded from {a.names}", file=sys.stderr)

    # Programs the hook saw link: name hashes only, but count them and keep their order.
    linked = []
    shvi_log = os.path.join(a.folder, "shvi.log")
    if os.path.exists(shvi_log):
        with open(shvi_log, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = re.search(r"script linked \S+ name (0x[0-9A-Fa-f]{8})", line)
                if m:
                    linked.append(m.group(1))

    rows, comments = parse_trace(os.path.join(a.folder, "native_trace.log"), names)

    with open(os.path.join(out, "native_trace.annotated.tsv"), "w", encoding="utf-8") as f:
        f.write("time\tos_thread\tprogram\tpc\tnative\trva\targs\treturns\n")
        for r in rows:
            f.write("\t".join([r["time"], r["tid"], program_name(r["program"], names), r["pc"], r["native"], r["rva"],
                               annotate(r["args"], names), annotate(r["ret"], names)]) + "\n")

    by_native = collections.defaultdict(list)
    by_program = collections.defaultdict(collections.Counter)
    files = []
    for r in rows:
        if r["native"] == "FILE_WRITE_OPEN":
            files.append(r)
            continue
        by_native[r["native"]].append(r)
        by_program[r["program"]][r["native"]] += 1

    plugin_lines = []
    plog = os.path.join(a.folder, "phone_logger.log")
    if os.path.exists(plog):
        with open(plog, encoding="utf-8", errors="replace") as f:
            plugin_lines = [line.rstrip("\n") for line in f]

    rep = []
    rep.append("# Phone logger report\n")
    rep.append(f"- native trace lines: {len(rows)} ({len(by_native)} natives, {len(by_program)} calling programs)")
    rep.append(f"- programs the hook saw link: {len(linked)}")
    rep.append(f"- files opened for writing: {len(files)}")
    rep.append(f"- phone_logger lines: {len(plugin_lines)}\n")

    rep.append("## Which programs call the traced natives\n")
    rep.append("Programs that call UIAPPS / UIEVENTS / DATABINDING natives while you use the phone are the phone's "
               "scripts (gap 1). Add their hashes to `programs =` in phone_logger.ini to diff their statics.\n")
    for prog, natives in sorted(by_program.items(), key=lambda kv: -sum(kv[1].values())):
        top = ", ".join(f"{n} x{c}" for n, c in natives.most_common(8))
        rep.append(f"- **{program_name(prog, names)}**: {sum(natives.values())} distinct calls: {top}")
    rep.append("")

    rep.append("## Natives: distinct calls, callers, examples\n")
    summary = {}
    for c in comments:
        m = re.search(r"calls (\S+) total (\d+) .* distinct (\d+)", c)
        if m:
            summary[m.group(1)] = (int(m.group(2)), int(m.group(3)))
    for native, rs in sorted(by_native.items(), key=lambda kv: (kv[0].startswith("_0x"), kv[0])):
        total = summary.get(native, (len(rs), len(rs)))[0]
        callers = collections.Counter(program_name(r["program"], names) for r in rs)
        rep.append(f"### {native} ({rs[0]['rva']})\n")
        rep.append(f"{total} calls, {len(rs)} distinct; callers: " + ", ".join(f"{p} x{c}" for p, c in callers.most_common(6)))
        rep.append("")
        rep.append("| time | program | pc | args | returns |")
        rep.append("|---|---|---|---|---|")
        for r in rs[:12]:
            args = annotate(r["args"], names).replace("|", "\\|")
            rep.append(f"| {r['time']} | {program_name(r['program'], names)} | {r['pc']} | `{args}` | "
                       f"`{annotate(r['ret'], names)}` |")
        if len(rs) > 12:
            rep.append(f"| ... | {len(rs) - 12} more in native_trace.annotated.tsv | | | |")
        rep.append("")

    rep.append("## Files opened for writing (gap 4)\n")
    for r in files:
        rep.append(f"- {r['time']} `{r['args']}` {r['ret']}")
    if not files:
        rep.append("- none logged (is `file_writes on` in native_trace.txt?)")
    rep.append("")

    # One timeline: plugin events, marks, file writes and the first call of each native.
    rep.append("## Timeline\n")
    events = []
    for line in plugin_lines:
        p = line.split("\t", 2)
        if len(p) == 3 and (not p[2].startswith("probe ") or p[2].startswith("probe: ")):
            events.append((p[0], "plugin", p[2]))
    seen = set()
    for r in rows:
        if r["native"] == "FILE_WRITE_OPEN":
            events.append((r["time"], "file", r["args"]))
        elif (r["native"], r["program"]) not in seen:
            seen.add((r["native"], r["program"]))
            events.append((r["time"], "trace", f"first call of {r['native']} from {program_name(r['program'], names)}: "
                                               f"{annotate(r['args'], names)[:160]}"))
    events.sort(key=lambda e: e[0])
    for t, src, text in events:
        rep.append(f"- `{t}` **{src}** {text}")

    with open(os.path.join(out, "phone_report.md"), "w", encoding="utf-8") as f:
        f.write("\n".join(rep) + "\n")
    print(f"wrote {os.path.join(out, 'phone_report.md')} and native_trace.annotated.tsv "
          f"({len(rows)} trace lines, {len(plugin_lines)} plugin lines)")


if __name__ == "__main__":
    main()
