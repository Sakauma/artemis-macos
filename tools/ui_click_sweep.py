#!/usr/bin/env python3
"""Automated UI click sweep for the HENPRI macOS host.

For every screen in SCREENS it first asks the engine for the list of enabled,
visible click registrations (host --ui-dump), then clicks each button's center
in an isolated process run and classifies the result:

  OK       hit registered, btn_clickex + btn_click reached Lua, no error
  DEAD     hit registered but no btn_click call (the save-grid class of bug)
  ERROR    Lua/eval error after the tap
  MISS     no click hit at the dumped center
  COVERED  the center hit a different layer (overlap); the emitted action is
           reported for that hit layer
  SKIPPED  destructive/quit buttons are intentionally not clicked

Every run uses --save-dir pointing at a copy of the save files, so save/load
buttons cannot touch the real save directory. `--frames`/`--tap`/`--exit` are
fixed-clock deterministic.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import hashlib

SCREENS = {
    "title":    {"nav": [], "dump": 1650, "click": 1700, "end": 1950},
    "load":     {"nav": [(440, 845, 1700)], "dump": 1950, "click": 2000, "end": 2300},
    "scenario": {"nav": [(800, 845, 1700)], "dump": 1950, "click": 2000, "end": 2300},
    "config":   {"nav": [(1250, 845, 1700)], "dump": 1950, "click": 2000, "end": 2300},
    "extra":    {"nav": [(1110, 845, 1700)], "dump": 1950, "click": 2000, "end": 2300},
    # In-game screens: load a checkpoint, let the scene settle, then use the
    # framework's flick-role keys (151 = UPFLICK -> backlog, 27 = Esc -> config).
    "backlog":  {"load": "save0003.dat@2500", "keys": [(151, 3300)],
                 "dump": 3500, "click": 3550, "end": 3850},
    "gameconfig": {"load": "save0003.dat@2500", "keys": [(27, 3300)],
                   "dump": 3500, "click": 3550, "end": 3850},
    "gallery":  {"nav": [(1110, 845, 1700), (1448, 216, 2000)],
                 "dump": 2200, "click": 2250, "end": 2500},
    "load_confirm": {"nav": [(440, 845, 1700), (192, 370, 2000)],
                     "dump": 2150, "click": 2200, "end": 2450},
    # The in-game save page is the same slot grid as load; the audit driver
    # reaches it through the framework's own adv_save() entry point.
    "save":     {"load": "save0003.dat@2500", "calls": [("adv_save", 3300)],
                 "dump": 3500, "click": 3550, "end": 3850},
    # ADV message-window dock: opened through the framework's own mwarea_open()
    # (the hover path that a real mouse takes).
    "advdock":  {"load": "save0003.dat@2500", "calls": [("mwarea_open", 3300)],
                 "dump": 3350, "click": 3400, "end": 3700},
}

SKIP_KEY_PREFIX = ("bt_exit", "bt_del", "bt_delete", "del", "bt_update", "bt_url")
ERROR_RE = re.compile(r"\[ERROR\].*(event |lua exec:|item |tag |click)")
CALL_RE = re.compile(r"lua: call ([A-Za-z0-9_\.]+)")
HIT_RE = re.compile(r"click: hit='([^']*)' registered=(\w+)")


def clone_save_dir(src_save_dir, out_dir):
    """Create an isolated per-worker scratch copy of a prepared save_dir."""
    work_dir = tempfile.mkdtemp(prefix="savedata-work-", dir=out_dir)
    if src_save_dir and os.path.isdir(src_save_dir):
        for name in os.listdir(src_save_dir):
            src_path = os.path.join(src_save_dir, name)
            if os.path.isfile(src_path):
                shutil.copy2(src_path, os.path.join(work_dir, name))
    return work_dir


def run_one(binary, game, save_dir, out_dir, tag, nav, click_xy, dump_frame,
            click_frame, end_frame, dump_path=None, timeout=120,
            load_slot=None, keys=None, calls=None, snapshots=None, hover=None,
            drag=None):
    # Each concurrent worker gets its own scratch copy of save_dir so parallel
    # artemis-mac processes never race or clobber a shared savedata/.
    worker_save_dir = clone_save_dir(save_dir, out_dir)
    cmd = [binary, game, "--os", "windows", "--save-dir", worker_save_dir,
           "--window", "800x450", "--frames", str(end_frame)]
    if load_slot:
        cmd += ["--load-slot", load_slot]
    for (x, y, f) in nav:
        cmd += ["--tap", f"{x},{y}@{f}"]
    for (k, f) in (keys or []):
        cmd += ["--key", f"{k}@{f}"]
    for (fn, f) in (calls or []):
        cmd += ["--calllua", f"{fn}@{f}"]
    if hover is not None:
        cmd += ["--hover", f"{hover[0]},{hover[1]}@{hover[2]}"]
    if drag is not None:
        cmd += ["--flick", f"{drag[0][0]},{drag[0][1]},{drag[1][0]},{drag[1][1]}@{drag[2]}"]
    for (path, f) in (snapshots or []):
        cmd += ["--snapshot", f"{path}@{f}"]
    if click_xy is not None:
        cmd += ["--tap", f"{click_xy[0]},{click_xy[1]}@{click_frame}"]
    if dump_path:
        cmd += ["--ui-dump", f"{dump_path}@{dump_frame}"]
    env = dict(os.environ)
    env["ARTC_FIXED_CLOCK"] = "1"
    env["ARTC_LUA_TRACE"] = "1"
    env["ARTC_CLICK_AUDIT"] = "1"
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
        return proc.returncode, proc.stdout + proc.stderr
    except subprocess.TimeoutExpired as e:
        return -9, (e.stdout or "") + (e.stderr or "") + "\n[timeout]"
    finally:
        shutil.rmtree(worker_save_dir, ignore_errors=True)


def parse_clickables(txt):
    rows = []
    for line in txt.splitlines():
        if not line or line.startswith("id\t"):
            continue
        p = line.split("\t")
        if len(p) < 14:
            continue
        rows.append({
            "id": p[0], "x": float(p[1]), "y": float(p[2]), "w": float(p[3]),
            "h": float(p[4]), "cx": float(p[5]), "cy": float(p[6]),
            "key": p[7], "name": p[8], "function": p[9], "click": p[10],
            "over": p[11], "out": p[12], "hit": p[13],
            "kind": p[14] if len(p) > 14 else "click",
        })
    return rows


def classify(txt, click_xy):
    if click_xy is None:
        return "SKIPPED", "no click"
    tap = f"scripted tap {click_xy[0]},{click_xy[1]}"
    lines = txt.splitlines()
    start = None
    for i, l in enumerate(lines):
        if tap in l:
            start = i
    if start is None:
        return "MISS", "tap not injected"
    tail = lines[start:]
    hit = None
    hit_registered = None
    calls = []
    error = None
    for l in tail:
        m = HIT_RE.search(l)
        if m and hit is None:
            hit, hit_registered = m.group(1), m.group(2)
        m = CALL_RE.search(l)
        if m:
            calls.append(m.group(1))
        if "lua exec:" in l or "[ERROR] event " in l:
            error = l.strip()
    if hit is None:
        return "MISS", "no click: hit line"
    if hit_registered == "no":
        return "MISS", f"hit {hit} has no registration"
    if error:
        return "ERROR", error[:300]
    filtered = any("click-audit:" in l and "filter=1" in l for l in tail)
    if filtered:
        return "FILTERED", f"hit {hit}; framework filter consumed the click"
    if "btn_click" not in calls:
        return "DEAD", f"hit {hit}; no btn_click; calls={calls[:8]}"
    # The framework's btn_click only performs the action after it resolved
    # btn.cursor; a lost `key` leaves no action call behind the generic ones.
    noise = {
        "btn_click", "btn_clickex", "btn_over", "btn_out", "estag_call", "fn.pop",
        "fn.push", "sesys_voiceend", "sv.loadstart", "restore", "mouse_autocursor",
        "mouse_autocursorlp", "setonpush_calllua", "call_lua", "se_active",
        "windowclose_default", "get_gamemode", "getBtnInfo", "getBtnID", "getBtnStat",
    }
    last_click = max(i for i, c in enumerate(calls) if c == "btn_click")
    action = None
    for c in calls[last_click + 1:]:
        if c not in noise:
            action = c
            break
    if action is None:
        return "DEAD", f"hit {hit}; btn_click reached but no action; calls={calls[:12]}"
    return "OK", f"hit {hit}; action={action}; calls={calls[:10]}"


def classify_drag(txt, drag_xy):
    tap = f"scripted flick {drag_xy[0]},{drag_xy[1]}"
    lines = txt.splitlines()
    start = None
    for i, l in enumerate(lines):
        if tap in l:
            start = i
    if start is None:
        return "DRAG_MISS", "flick not injected"
    tail = lines[start:]
    began = any("drag: begin" in l for l in tail)
    calls = []
    error = None
    for l in tail:
        m = CALL_RE.search(l)
        if m:
            calls.append(m.group(1))
        if "lua exec:" in l or "[ERROR] event " in l:
            error = l.strip()
    if error:
        return "DRAG_ERROR", error[:300]
    if not began:
        return "DRAG_MISS", f"no drag: begin; calls={calls[:8]}"
    fn = [c for c in calls if "drag" in c.lower()]
    if not fn:
        return "DRAG_DEAD", f"drag began but no drag handler call; calls={calls[:10]}"
    return "DRAG_OK", f"drag began; calls={calls[:10]}"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="build-mac/artemis-mac")
    ap.add_argument("--game", required=True)
    ap.add_argument("--out", default="/tmp/ui-sweep")
    ap.add_argument("--workers", type=int, default=4)
    ap.add_argument("--only", default="", help="comma separated screen names")
    ap.add_argument("--mode", choices=("click", "drag"), default="click",
                    help="click clicks each button; drag drags each drag registration")
    args = ap.parse_args()

    os.makedirs(args.out, exist_ok=True)
    save_src = os.path.join(args.game, "savedata") if os.path.isdir(os.path.join(args.game, "savedata")) else args.game
    save_dir = os.path.join(args.out, "savedata")
    if os.path.isdir(save_dir):
        shutil.rmtree(save_dir)
    os.makedirs(save_dir)
    copied = 0
    for name in os.listdir(save_src):
        if name in ("system.dat", "saveg.dat") or (
            name.startswith("save") and (name.endswith(".dat") or name.endswith(".png"))
        ):
            src_path = os.path.join(save_src, name)
            if os.path.isfile(src_path):
                shutil.copy2(src_path, os.path.join(save_dir, name))
                copied += 1
    print(f"save dir: {save_dir} ({copied} files)", flush=True)

    screens = [s for s in SCREENS if not args.only or s in args.only.split(",")]
    report = []
    jobs = []

    # Phase 1: dump clickables per screen.
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = {}
        for screen in screens:
            cfg = SCREENS[screen]
            dump = os.path.join(args.out, f"{screen}.tsv")
            if os.path.exists(dump):
                os.unlink(dump)
            futs[ex.submit(run_one, args.binary, args.game, save_dir, args.out,
                           screen, cfg.get("nav", []), None, cfg["dump"], cfg["click"],
                           cfg["end"], dump, 120, cfg.get("load"),
                           cfg.get("keys"), cfg.get("calls"))] = screen
        screen_rows = {}
        for fut in concurrent.futures.as_completed(futs):
            screen = futs[fut]
            rc, txt = fut.result()
            dump = os.path.join(args.out, f"{screen}.tsv")
            rows = []
            if os.path.exists(dump):
                rows = parse_clickables(open(dump, encoding="utf-8", errors="replace").read())
            print(f"[dump] {screen}: rc={rc} rows={len(rows)}", flush=True)
            if rc != 0:
                print(f"  screen run failed; tail: {txt[-400:]}", flush=True)
            screen_rows[screen] = rows

    # Phase 2: one isolated run per clickable row.
    tasks = []
    seen = set()
    for screen in screens:
        for r in screen_rows.get(screen, []):
            if args.mode == "click" and r.get("kind", "click") != "click":
                continue
            if args.mode == "drag" and r.get("kind") != "drag":
                continue
            target = (r["hit"] or r["id"]) if args.mode == "click" else r["id"]
            key = r["key"]
            if args.mode == "click" and any(key.startswith(p) for p in SKIP_KEY_PREFIX):
                report.append((screen, r["id"], target, key, "SKIPPED", "destructive/quit key"))
                continue
            uniq = (screen, target, key)
            if uniq in seen:
                continue
            seen.add(uniq)
            tasks.append((screen, r))

    def work(task):
        screen, r = task
        cfg = SCREENS[screen]
        cx, cy = int(round(r["cx"])), int(round(r["cy"]))
        stem = f"shot-{screen}-{r['id']}-{cx}-{cy}".replace("/", "_")
        pre = os.path.join(args.out, stem + "-pre.png")
        post = os.path.join(args.out, stem + "-post.png")
        for p in (pre, post):
            if os.path.exists(p):
                os.unlink(p)
        if args.mode == "drag":
            # Drag registrations are pins/tracks: press the center, move 60px
            # along the axis named by the handler (X/Y).
            fn = r.get("function", "")
            ex = cx + (60 if "X" in fn else 0)
            ey = cy + (60 if "Y" in fn else 0)
            rc, txt = run_one(args.binary, args.game, save_dir, args.out, screen,
                              cfg.get("nav", []), None, cfg["dump"], cfg["click"],
                              cfg["end"], None, 120, cfg.get("load"),
                              cfg.get("keys"), cfg.get("calls"),
                              [(pre, max(0, cfg["click"] - 20)),
                               (post, cfg["click"] + 90)],
                              None, [(cx, cy), (ex, ey), cfg["click"]])
            status, detail = classify_drag(txt, (cx, cy))
        else:
            rc, txt = run_one(args.binary, args.game, save_dir, args.out, screen,
                              cfg.get("nav", []), (cx, cy), cfg["dump"], cfg["click"],
                              cfg["end"], None, 120, cfg.get("load"),
                              cfg.get("keys"), cfg.get("calls"),
                              [(pre, max(0, cfg["click"] - 20)),
                               (post, cfg["click"] + 90)],
                              (cx, cy, max(0, cfg["click"] - 40)))
            status, detail = classify(txt, (cx, cy))
        same = False
        if os.path.exists(pre) and os.path.exists(post):
            h1 = hashlib.sha256(open(pre, "rb").read()).hexdigest()
            h2 = hashlib.sha256(open(post, "rb").read()).hexdigest()
            same = h1 == h2
            for p in (pre, post):
                try:
                    os.unlink(p)
                except OSError:
                    pass
        if status == "OK" and same:
            status = "NO_VISIBLE_CHANGE"
            detail += "; screenshots identical before/after"
        elif status == "OK":
            detail += "; screenshot changed"
        if status in ("DEAD", "ERROR") and rc != 0 and "timeout" not in txt:
            status = "ERROR"
            detail += f"; process rc={rc}"
        return (screen, r["id"], r["hit"] or r["id"], r["key"], status, detail), txt

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(work, t) for t in tasks]
        for fut in concurrent.futures.as_completed(futs):
            res, txt = fut.result()
            results.append(res)
            print(f"[{res[4]}] {res[0]} {res[1]} key={res[3]} :: {res[5][:160]}", flush=True)
            if res[4] in ("DEAD", "ERROR", "DRAG_DEAD", "DRAG_ERROR", "DRAG_MISS"):
                path = os.path.join(args.out, f"fail-{res[0]}-{res[1]}.log".replace("/", "_"))
                open(path, "w", encoding="utf-8").write(txt)

    report.extend(results)
    report.sort(key=lambda x: (x[0], x[1]))
    tsv = os.path.join(args.out, "report.tsv")
    with open(tsv, "w", encoding="utf-8") as f:
        f.write("screen\tid\thit\tkey\tstatus\tdetail\n")
        for row in report:
            f.write("\t".join(str(x) for x in row) + "\n")
    md = os.path.join(args.out, "report.md")
    counts = {}
    for row in report:
        counts[row[4]] = counts.get(row[4], 0) + 1
    with open(md, "w", encoding="utf-8") as f:
        f.write("# UI click sweep\n\n")
        f.write(f"- binary: `{args.binary}`\n- game: `{args.game}`\n")
        f.write(f"- save dir: `{save_dir}` ({copied} files)\n")
        f.write(f"- screens: {', '.join(screens)}\n")
        f.write("- counts: " + ", ".join(f"{k}={v}" for k, v in sorted(counts.items())) + "\n\n")
        for screen in screens:
            rows = [r for r in report if r[0] == screen]
            if not rows:
                continue
            f.write(f"## {screen}\n\n| id | hit | key | status | detail |\n|---|---|---|---|---|\n")
            for _s, rid, hit, key, status, detail in rows:
                f.write(f"| `{rid}` | `{hit}` | `{key}` | **{status}** | {detail.replace('|','/')} |\n")
            f.write("\n")
    print(f"\nreport: {md}\ncounts: {counts}", flush=True)
    bad = (counts.get("DEAD", 0) + counts.get("ERROR", 0) +
           counts.get("DRAG_DEAD", 0) + counts.get("DRAG_ERROR", 0))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
