"""Reliability report for the Smart Bin 72-hour test.

Reads the CSV logs that Node-RED writes (<home>/smartbin-data/readings.csv and events.csv)
and prints a Markdown summary for the Final Report: uptime, messages expected vs. received,
reboots, and every gap in the data with its most likely cause.

Usage (standard library only; matplotlib is optional, for --plot):
    python tools/reliability_report.py
    python tools/reliability_report.py --start 2026-11-14T18:00 --end 2026-11-17T18:00
    python tools/reliability_report.py --dir C:/Users/me/smartbin-data --plot gaps.png > reliability.md

How gaps are explained:
  * uptime_s went down  -> the board rebooted (reset reason from the "boot" event, if logged)
  * seq jumped          -> the board kept running and counting, but messages never reached
                           Node-RED: Wi-Fi/broker outage (a "reconnect" or "offline" event
                           confirms it) or Node-RED/laptop was not running (no events at all)
  * neither             -> the board itself stopped publishing (should not happen)
"""
import argparse
import csv
import os
from datetime import datetime, timedelta, timezone

INTERVAL_S = 10          # PUBLISH_EVERY_MS in main.cpp
GAP_FACTOR = 2.5         # a gap is anything longer than 2.5 publish intervals (25 s)


def parse_time(s):
    s = s.strip()
    dt = datetime.fromisoformat(s.replace("Z", "+00:00"))
    if dt.tzinfo is None:            # --start/--end typed in local time
        dt = dt.astimezone()
    return dt.astimezone(timezone.utc)


def load_csv(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def num(v, default=None):
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def fmt_dur(seconds):
    seconds = int(round(seconds))
    h, rem = divmod(seconds, 3600)
    m, s = divmod(rem, 60)
    return f"{h}h {m:02d}m {s:02d}s" if h else f"{m}m {s:02d}s"


def local(dt):
    return dt.astimezone().strftime("%a %b %d %H:%M:%S")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dir", default=os.path.join(os.path.expanduser("~"), "smartbin-data"),
                    help="folder with readings.csv and events.csv (default: ~/smartbin-data)")
    ap.add_argument("--start", help="test start, e.g. 2026-11-14T18:00 (local time); default: first reading")
    ap.add_argument("--end", help="test end; default: last reading")
    ap.add_argument("--plot", help="also save a timeline PNG here (needs matplotlib)")
    args = ap.parse_args()

    readings = []
    for r in load_csv(os.path.join(args.dir, "readings.csv")):
        try:
            readings.append({
                "t": parse_time(r["time"]), "seq": int(num(r["seq"])), "uptime": num(r["uptime_s"]),
                "rssi": num(r.get("rssi")), "level": r.get("level", ""), "fill": num(r.get("fill_pct"), -1),
                "gas": num(r.get("gas_v")),
            })
        except (KeyError, TypeError, ValueError):
            continue    # skip a half-written or malformed line
    events = []
    for e in load_csv(os.path.join(args.dir, "events.csv")):
        try:
            events.append({"t": parse_time(e["time"]), "event": e["event"], "detail": e.get("detail", "")})
        except (KeyError, ValueError):
            continue

    if not readings:
        raise SystemExit(f"No readings found in {args.dir}/readings.csv")
    readings.sort(key=lambda r: r["t"])
    events.sort(key=lambda e: e["t"])

    start = parse_time(args.start) if args.start else readings[0]["t"]
    end = parse_time(args.end) if args.end else readings[-1]["t"]
    rows = [r for r in readings if start <= r["t"] <= end]
    evs = [e for e in events if start <= e["t"] <= end]
    if not rows:
        raise SystemExit("No readings inside the chosen window")
    window_s = (end - start).total_seconds()

    # ---- split into boot segments (uptime going down = reboot) ----
    segments, cur = [], [rows[0]]
    for prev, r in zip(rows, rows[1:]):
        if r["uptime"] < prev["uptime"] or r["seq"] < prev["seq"]:
            segments.append(cur)
            cur = []
        cur.append(r)
    segments.append(cur)

    # Messages the board numbered (seq) vs. messages that reached Node-RED
    expected = 0
    for i, seg in enumerate(segments):
        first_seq = seg[0]["seq"] if i == 0 else 1   # after a reboot seq restarts at 1
        expected += seg[-1]["seq"] - first_seq + 1
    received = len(rows)
    expected_by_time = int(window_s // INTERVAL_S) + 1

    # ---- gaps ----
    gaps = []
    edges = [("start", start, None)] + [(None, r["t"], r) for r in rows] + [("end", end, None)]
    for (_, t0, r0), (_, t1, r1) in zip(edges, edges[1:]):
        dt = (t1 - t0).total_seconds()
        if dt <= INTERVAL_S * GAP_FACTOR:
            continue
        # the reconnect/boot "info" message arrives just after the gap ends, so look a bit past it
        inside = [e for e in evs if t0 <= e["t"] <= t1 + timedelta(seconds=60)]
        gaps.append(explain_gap(t0, t1, dt, r0, r1, inside))

    gap_total = sum(g["dur"] for g in gaps)
    reboots = len(segments) - 1
    down_s = sum(g["device_down"] for g in gaps)

    # ---- report ----
    rssi = [r["rssi"] for r in rows if r["rssi"] is not None]
    levels = {}
    for r in rows:
        levels[r["level"]] = levels.get(r["level"], 0) + 1
    boots = [e for e in evs if e["event"] == "boot"]
    reconnects = [e for e in evs if e["event"] == "reconnect"]
    offlines = [e for e in evs if e["event"] == "status" and "offline" in e["detail"]]

    out = []
    out.append("## Reliability test results\n")
    out.append(f"**Window:** {local(start)} to {local(end)} ({fmt_dur(window_s)})\n")
    out.append("| Metric | Value |")
    out.append("|---|---|")
    out.append(f"| Data coverage (time with readings arriving) | {100 * (1 - gap_total / window_s):.2f}% |")
    out.append(f"| Device uptime (board running) | {100 * (1 - down_s / window_s):.2f}% |")
    out.append(f"| Messages expected (from `seq`) | {expected} |")
    out.append(f"| Messages expected (window / {INTERVAL_S} s) | {expected_by_time} |")
    out.append(f"| Messages received | {received} ({100 * received / max(expected, 1):.2f}% of seq-expected) |")
    out.append(f"| Messages lost | {max(expected - received, 0)} |")
    out.append(f"| Reboots | {reboots}" + (f" (reasons: {', '.join(reason_of(e) for e in boots)})" if boots else "") + " |")
    out.append(f"| Reconnects logged by the board | {len(reconnects)} |")
    out.append(f"| Broker 'offline' (last will) events | {len(offlines)} |")
    out.append(f"| Gaps longer than {INTERVAL_S * GAP_FACTOR:.0f} s | {len(gaps)}, total {fmt_dur(gap_total)} |")
    if rssi:
        out.append(f"| Wi-Fi RSSI min / avg / max | {min(rssi):.0f} / {sum(rssi) / len(rssi):.1f} / {max(rssi):.0f} dBm |")
    out.append(f"| Odor level readings | " + ", ".join(f"{k} {v}" for k, v in sorted(levels.items())) + " |")
    out.append("")
    if gaps:
        out.append("### Every gap\n")
        out.append("| # | From | To | Length | Likely cause |")
        out.append("|---|---|---|---|---|")
        for i, g in enumerate(gaps, 1):
            out.append(f"| {i} | {local(g['t0'])} | {local(g['t1'])} | {fmt_dur(g['dur'])} | {g['cause']} |")
        out.append("")
    else:
        out.append("No gaps longer than the threshold.\n")
    print("\n".join(out))

    if args.plot:
        plot(args.plot, rows, gaps, start, end)


def field(e, key, default="?"):
    """Pull key=value out of an events.csv detail string."""
    for part in e["detail"].split():
        if part.startswith(key + "="):
            return part[len(key) + 1:]
    return default


def reason_of(e):
    return field(e, "reset")


def explain_gap(t0, t1, dt, r0, r1, inside):
    g = {"t0": t0, "t1": t1, "dur": dt, "device_down": 0.0}
    boot = next((e for e in inside if e["event"] == "boot"), None)
    reconnect = next((e for e in inside if e["event"] == "reconnect"), None)
    offline = any(e["event"] == "status" and "offline" in e["detail"] for e in inside)

    if r0 is None or r1 is None:
        g["cause"] = "No data at the " + ("start" if r0 is None else "end") + " of the window"
        return g
    if r1["uptime"] < r0["uptime"]:
        # board rebooted: it was off from (last message) until (first message - its uptime)
        boot_time = (t1 - t0).total_seconds() - r1["uptime"]
        g["device_down"] = max(boot_time, 0.0)
        why = reason_of(boot) if boot else "reason not logged"
        g["cause"] = f"Board rebooted ({why}); was off ~{fmt_dur(g['device_down'])}"
        return g
    lost = r1["seq"] - r0["seq"] - 1
    if lost > 0:
        if reconnect:
            g["cause"] = (f"Wi-Fi/broker outage: board stayed up, {lost} msgs lost, reconnected on its own "
                          f"(board measured {field(reconnect, 'outage_s')} s offline)")
        elif offline:
            g["cause"] = f"Board dropped off the broker (last will 'offline'); {lost} msgs lost"
        elif not inside:
            g["cause"] = f"{lost} msgs sent but not logged, no events either: Node-RED/laptop likely not running"
        else:
            g["cause"] = f"{lost} msgs lost in transit"
        return g
    g["cause"] = "Board stopped publishing but did not reboot (check serial log)"
    return g


def plot(path, rows, gaps, start, end):
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        print("(matplotlib not installed: pip install matplotlib to get --plot)")
        return
    fig, (a1, a2) = plt.subplots(2, 1, figsize=(11, 5), sharex=True)
    t = [r["t"].astimezone() for r in rows]
    a1.plot(t, [r["gas"] for r in rows], lw=0.8)
    a1.set_ylabel("Gas (V)")
    a2.plot(t, [r["rssi"] for r in rows], lw=0.8, color="tab:green")
    a2.set_ylabel("RSSI (dBm)")
    for g in gaps:
        for ax in (a1, a2):
            ax.axvspan(g["t0"].astimezone(), g["t1"].astimezone(), color="tab:red", alpha=0.25, lw=0)
    a1.set_title("Smart Bin 72-hour test (red = no data)")
    fig.autofmt_xdate()
    fig.tight_layout()
    fig.savefig(path, dpi=150)
    print(f"Saved plot to {path}")


if __name__ == "__main__":
    main()
