#!/usr/bin/env python3
"""Keyboard navigation sweep for the HENPRI macOS host.

For each UI screen it injects the common navigation keys (arrows, Enter, Esc,
Tab, Backspace, PgUp/PgDn, Space) via the host's --key option and records:

  BOUND     the framework's setonpush_calllua ran (the key reached the UI)
  UNBOUND   no handler; the key is simply not used on this screen
  ERROR     Lua error after the key
  changed   whether the before/after screenshots differ

This is a coverage/robustness check, not a strict pass/fail: many keys are
legitimately unbound on individual screens. Any ERROR or crash fails the run.
"""
import argparse
import concurrent.futures
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ui_click_sweep as uis  # noqa: E402

KEYS = [
    ("Up", 38), ("Down", 40), ("Left", 37), ("Right", 39),
    ("Enter", 13), ("Esc", 27), ("Tab", 9), ("Backspace", 8),
    ("PageUp", 33), ("PageDown", 34), ("Space", 32),
]

SCREENS = {
    "title":    dict(nav=[], click=1700, end=2000),
    "load":     dict(nav=[(440, 845, 1700)], click=2000, end=2300),
    "config":   dict(nav=[(1250, 845, 1700)], click=2000, end=2300),
    "gallery":  dict(nav=[(1110, 845, 1700), (1448, 216, 2000)], click=2250, end=2550),
    "backlog":  dict(load="save0003.dat@2500", click=3500, end=3800),
    "advdock":  dict(load="save0003.dat@2500", calls=[("mwarea_open", 3300)],
                     click=3400, end=3700),
    "save":     dict(load="save0003.dat@2500", calls=[("adv_save", 3300)],
                     click=3550, end=3850),
}


def work(binary, game, save_dir, out, screen, name, vk):
    cfg = SCREENS[screen]
    frame = cfg["click"]
    pre = os.path.join(out, f"key-{screen}-{name}-{vk}-pre.png")
    post = os.path.join(out, f"key-{screen}-{name}-{vk}-post.png")
    for p in (pre, post):
        if os.path.exists(p):
            os.unlink(p)
    rc, txt = uis.run_one(binary, game, save_dir, out, screen,
                          cfg.get("nav", []), None, frame, frame, cfg["end"],
                          None, 120, cfg.get("load"), [(vk, frame)], cfg.get("calls"),
                          [(pre, frame - 20), (post, frame + 90)],
                          None, None)
    lines = txt.splitlines()
    idx = None
    for i, l in enumerate(lines):
        if "scripted key" in l and f" {vk} " in l:
            idx = i
    tail = lines[idx:] if idx is not None else lines
    bound = any("setonpush_calllua" in l for l in tail)
    errors = [l for l in tail if "lua exec:" in l or "[ERROR] event " in l]
    same = False
    if os.path.exists(pre) and os.path.exists(post):
        same = (hashlib.sha256(open(pre, "rb").read()).hexdigest() ==
                hashlib.sha256(open(post, "rb").read()).hexdigest())
        for p in (pre, post):
            try:
                os.unlink(p)
            except OSError:
                pass
    if errors:
        return screen, name, vk, "ERROR", errors[0][:240], rc
    if bound:
        return screen, name, vk, "BOUND", "changed" if not same else "no visible change", rc
    return screen, name, vk, "UNBOUND", "", rc


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="build-mac/artemis-mac")
    ap.add_argument("--game", required=True)
    ap.add_argument("--out", default="/tmp/ui-key-sweep")
    ap.add_argument("--workers", type=int, default=6)
    ap.add_argument("--only", default="")
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    src = os.path.join(args.game, "savedata") if os.path.isdir(os.path.join(args.game, "savedata")) else args.game
    save_dir = os.path.join(args.out, "savedata")
    import shutil
    if os.path.isdir(save_dir):
        shutil.rmtree(save_dir)
    os.makedirs(save_dir, exist_ok=True)
    for n in os.listdir(src):
        if n in ("system.dat", "saveg.dat") or (
            n.startswith("save") and (n.endswith(".dat") or n.endswith(".png"))
        ):
            src_path = os.path.join(src, n)
            if os.path.isfile(src_path):
                shutil.copy2(src_path, os.path.join(save_dir, n))

    screens = [s for s in SCREENS if not args.only or s in args.only.split(",")]
    rows = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.workers) as ex:
        futs = [ex.submit(work, args.binary, args.game, save_dir, args.out,
                          s, name, vk) for s in screens for name, vk in KEYS]
        for fut in concurrent.futures.as_completed(futs):
            r = fut.result()
            rows.append(r)
            print(f"[{r[3]}] {r[0]:8s} {r[1]:10s} {r[4][:100]}", flush=True)
    rows.sort(key=lambda r: (r[0], r[2]))
    report = os.path.join(args.out, "report.tsv")
    with open(report, "w", encoding="utf-8") as f:
        f.write("screen\tkey\tvk\tstatus\tdetail\trc\n")
        for r in rows:
            f.write("\t".join(str(x) for x in r) + "\n")
    counts = {}
    for r in rows:
        counts[r[3]] = counts.get(r[3], 0) + 1
    print("counts:", counts)
    print("report:", report)
    return 1 if counts.get("ERROR", 0) else 0


if __name__ == "__main__":
    sys.exit(main())
