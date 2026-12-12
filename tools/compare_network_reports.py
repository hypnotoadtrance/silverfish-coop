"""Compare recorded co-op report windows around one observed spike."""

import argparse
import csv
from datetime import datetime, timezone
import json
import math
from pathlib import Path


START = "started_unix_ms"
END = "ended_unix_ms"
CONTEXT = ("map", "lobby_members")
METRICS = {
    "adapter": "adapter_peak_received_bytes",
    "wifi": "adapter_wifi_peak_received_bytes",
    "ethernet": "adapter_ethernet_peak_received_bytes",
    "steam": "steam_received_bytes",
    "sdk": "sdk_received_bytes",
    "quic": "quic_received_bytes",
    "frame": "longest_frame_us",
    "heartbeat": "gameplay_heartbeat_max_rtt_us",
    "interaction": "guest_interaction_round_trip_max_us",
}
BYTE_FIELDS = tuple(METRICS[metric] for metric in ("adapter", "wifi", "ethernet", "steam", "sdk", "quic"))
PRESENTMON_FIELDS = {"Application", "ProcessID", "SwapChainAddress", "CPUStartQPCTime",
                    "FrameTime", "GPUBusy", "DisplayLatency", "DisplayedTime"}


def utc_timestamp(value):
    try:
        timestamp = datetime.fromisoformat(value)
        if timestamp.utcoffset() is None:
            raise ValueError
        return round(timestamp.timestamp() * 1000)
    except (ValueError, OSError, OverflowError) as error:
        raise argparse.ArgumentTypeError("use an ISO 8601 timestamp with a UTC offset") from error


def read_report(path):
    report = json.loads(path.read_text(encoding="utf-8-sig"))
    if not isinstance(report, dict) or report.get("measurement") != "silverfish_steam_message_bytes":
        raise ValueError(f"{path} is not a Silverfish network report")
    try:
        timeline = report["sample_timeline"]
        columns = timeline["columns"]
        if not {START, END, *CONTEXT}.issubset(columns) or len(set(columns)) != len(columns):
            raise ValueError
        windows = [dict(zip(columns, row, strict=True)) for row in timeline["intervals"]]
        for row in windows:
            if type(row[START]) is not int or type(row[END]) is not int or row[START] >= row[END]:
                raise ValueError
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError(f"{path} has an invalid sample timeline") from error
    return path, report, windows


def context(window):
    return tuple(window[field] for field in CONTEXT)


def overlap(window, reference):
    return max(0, min(window[END], reference[END]) - max(window[START], reference[START]))


def value(window, field):
    sample = window.get(field)
    if type(sample) is not int or sample < 0:
        return None
    return round(sample * 8000 / (window[END] - window[START])) if field in BYTE_FIELDS else sample


def peak_window(windows, field):
    measured = [window for window in windows if value(window, field) is not None]
    if field in BYTE_FIELDS:
        full = [window for window in measured if window[END] - window[START] >= 1000]
        measured = full or measured
    return max(measured, key=lambda window: value(window, field), default=None)


def utc_display(milliseconds):
    return datetime.fromtimestamp(milliseconds / 1000, timezone.utc).isoformat(timespec="milliseconds")


def milliseconds(cell):
    try:
        number = float(cell)
    except (TypeError, ValueError):
        return None
    return number if math.isfinite(number) and number >= 0 else None


def pacing_samples(values):
    if not values:
        return None
    samples = sorted(values)
    rank = (95 * len(samples) + 99) // 100
    return {"samples": len(samples), "p95_us": round(samples[rank - 1] * 1000),
            "max_us": round(samples[-1] * 1000)}


def presentation_window(path, report, window):
    offset = report.get("qpc_unix_offset_ms")
    if type(offset) not in (int, float) or not math.isfinite(offset) or offset <= 0:
        raise ValueError(f"{path} requires the network report from the same PC with a Windows QPC clock offset")
    chains = {}
    with path.open(encoding="utf-8-sig", newline="") as capture:
        frames = csv.DictReader(capture)
        if not PRESENTMON_FIELDS.issubset(frames.fieldnames or ()):
            raise ValueError(f"{path} needs PresentMon --v2_metrics --qpc_time_ms with GPU and display capture")
        for row in frames:
            if (row.get("Application") or "").lower() != "silverfish-win64-shipping.exe":
                continue
            clock = milliseconds(row["CPUStartQPCTime"])
            pid = row["ProcessID"] or ""
            swapchain = row["SwapChainAddress"]
            if clock is None or not pid.isascii() or not pid.isdecimal() or not swapchain:
                continue
            start = offset + clock
            latency = milliseconds(row["DisplayLatency"])
            duration = milliseconds(row["DisplayedTime"])
            displayed_at = start + latency if latency is not None else None
            cpu_match = window[START] <= start < window[END]
            display_match = (displayed_at is not None and duration is not None and duration > 0
                             and displayed_at < window[END] and displayed_at + duration > window[START])
            if not cpu_match and not display_match:
                continue
            cpu, gpu, display = chains.setdefault((pid, swapchain), ([], [], []))
            if cpu_match:
                if (frame_time := milliseconds(row["FrameTime"])) is not None and frame_time > 0:
                    cpu.append(frame_time)
                if (gpu_time := milliseconds(row["GPUBusy"])) is not None:
                    gpu.append(gpu_time)
            if display_match:
                display.append(duration)
    return {"capture": str(path), "swapchains": [
        {"pid": int(pid), "swapchain": chain, "cpu_frame": pacing_samples(cpu),
         "gpu_busy": pacing_samples(gpu), "displayed_frame": pacing_samples(display)}
        for (pid, chain), (cpu, gpu, display) in chains.items()
    ]}


def comparison(reports, at, metric, presentmon=None):
    _, _, windows = reports[0]
    field = METRICS[metric]
    if at is None:
        reference = peak_window(windows, field)
        if reference is None:
            raise ValueError(f"the first report has no {metric} samples")
    else:
        reference = next((row for row in windows if row[START] <= at < row[END]), None)
        if reference is None:
            raise ValueError("the first report has no window covering the requested time")

    area, members = context(reference)
    rows = []
    for index, (path, report, windows) in enumerate(reports):
        if index == 0:
            match = reference
        elif area is None or members is None:
            match = None
        else:
            match = max((row for row in windows
                         if context(row) == (area, members) and overlap(row, reference)
                         and (at is None or row[START] <= at < row[END])),
                        key=lambda row: overlap(row, reference), default=None)
        entry = {"report": str(path), "role": report.get("role"), "version": report.get("version"),
                 "omitted_intervals": report["sample_timeline"].get("omitted_intervals")}
        if match is None:
            entry["status"] = ("reference_map_or_lobby_size_unavailable" if area is None or members is None
                               else "no_matching_window")
        else:
            entry.update(window=match, overlap_ms=overlap(match, reference),
                         receive_bps={column.removesuffix("_bytes"): value(match, column) for column in BYTE_FIELDS})
            if presentmon and (capture := presentmon.get(path.resolve())):
                entry["presentation"] = presentation_window(capture, report, match)
        rows.append(entry)
    return {"reference_started_utc": utc_display(reference[START]), "reference_ended_utc": utc_display(reference[END]),
            "selected_by": "reported_time" if at is not None else metric, "reports": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reports", type=Path, nargs="+", help="Reference report first, then host or guest reports")
    selection = parser.add_mutually_exclusive_group()
    selection.add_argument("--at", type=utc_timestamp, help="Select the sample containing this ISO 8601 time with offset")
    selection.add_argument("--peak", choices=METRICS, default="adapter", help="Select a peak in the reference report")
    parser.add_argument("--presentmon", action="append", default=[], nargs=2, metavar=("REPORT", "CSV"), type=Path,
                        help="Match an optional PresentMon capture to its network report")
    args = parser.parse_args()
    try:
        presentmon = {report.resolve(): capture for report, capture in args.presentmon}
        if len(presentmon) != len(args.presentmon) or not presentmon.keys() <= {path.resolve() for path in args.reports}:
            raise ValueError("each --presentmon capture must name a different report from the input list")
        result = comparison([read_report(path) for path in args.reports], args.at, args.peak, presentmon)
    except (OSError, ValueError, OverflowError, csv.Error) as error:
        parser.error(str(error))
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
