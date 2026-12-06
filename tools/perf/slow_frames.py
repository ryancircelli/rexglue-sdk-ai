#!/usr/bin/env python3
"""Compare frame-stage and audio timing from two runs' frame CSVs and logs."""
import argparse
import csv
import re

STAGES = ("cpu_ms", "gpu_ms", "present_wait_ms", "compile_ms")


def frame_metrics(csv_path):
    presents = {}
    values = {}
    with open(csv_path, newline="") as f:
        for row in csv.DictReader(f):
            try:
                frame = int(row["frame_id"])
                t = int(row["time_us"])
                duration = int(row["duration_us"])
                uptime = int(row.get("uptime_us") or t)
            except (KeyError, ValueError, TypeError):
                continue
            event = row.get("event")
            if event == "guest_swap" and frame:
                presents[frame] = (t, uptime)
            elif frame:
                entry = values.setdefault(frame, {name: 0 for name in STAGES})
                if event == "cpu_frame_us":
                    entry["cpu_ms"] += duration / 1000
                elif event == "drawable_wait" or event == "frame_slot_wait":
                    entry["present_wait_ms"] += duration / 1000
                elif event == "shader_compile_us":
                    entry["compile_ms"] += duration / 1000
                elif event == "gpu_cb" and duration:
                    entry.setdefault("gpu_intervals", []).append((t, t + duration))

    ordered = sorted(presents.items(), key=lambda item: item[1][0])
    metrics = {}
    previous = None
    for frame, (t, uptime) in ordered:
        item = values.setdefault(frame, {name: 0 for name in STAGES})
        # Stage events tagged F cover the interval ending at guest_swap F+1.
        stage_item = values.get(frame - 1, {})
        for stage in STAGES:
            item[stage] = stage_item.get(stage, 0)
        item["gpu_intervals"] = stage_item.get("gpu_intervals", [])
        item["t_us"] = t
        item["uptime_us"] = uptime
        item["frame_ms"] = 0 if previous is None else (t - previous) / 1000
        previous = t
        spans = sorted(item.pop("gpu_intervals", []))
        total = 0
        if spans:
            left, right = spans[0]
            for start, end in spans[1:]:
                if start <= right:
                    right = max(right, end)
                else:
                    total += right - left
                    left, right = start, end
            total += right - left
        item["gpu_ms"] = total / 1000
        metrics[frame] = item
    return metrics


def audio_events(log_path):
    events = []
    patterns = (("wake_uptime_us", "audio_wake_late"),
                ("starved_uptime_us", "audio_starved"))
    with open(log_path, errors="replace") as f:
        for line in f:
            for field, kind in patterns:
                match = re.search(rf"{field}=([0-9,]*)", line)
                if match:
                    events.extend((int(value), kind)
                                  for value in match.group(1).split(",") if value)
    return events


def compare(a_csv, a_log, b_csv, b_log, threshold_ms):
    a = frame_metrics(a_csv)
    b = frame_metrics(b_csv)
    audio = audio_events(b_log)
    ordered = sorted((row["uptime_us"], frame) for frame, row in b.items())
    starts = {frame: (ordered[i - 1][0] if i else t)
              for i, (t, frame) in enumerate(ordered)}
    for frame, row in sorted(b.items()):
        if row["frame_ms"] <= threshold_ms:
            continue
        old = a.get(frame - 1, {})
        grew = []
        for stage in STAGES:
            delta = row.get(stage, 0) - old.get(stage, 0)
            if delta > 0.05:
                grew.append(f"{stage} +{delta:.2f} ms")
        start, end = starts[frame], row["uptime_us"]
        audio_kinds = sorted({kind for at, kind in audio if start < at <= end})
        print(f"frame {frame}: {row['frame_ms']:.2f} ms; stages: "
              f"{', '.join(grew) if grew else 'none grew'}; audio: "
              f"{', '.join(audio_kinds) if audio_kinds else 'no wake/starve'}")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--a-csv", required=True, help="baseline frames-*.csv")
    p.add_argument("--a-log", required=True, help="baseline game log")
    p.add_argument("--b-csv", required=True, help="comparison frames-*.csv")
    p.add_argument("--b-log", required=True, help="comparison game log")
    p.add_argument("--threshold-ms", type=float, default=20.0)
    args = p.parse_args()
    compare(args.a_csv, args.a_log, args.b_csv, args.b_log, args.threshold_ms)


if __name__ == "__main__":
    main()
