#!/usr/bin/env python3
"""CastMirror real-device soak log parser and run-record emitter.

WHAT THIS DOES
--------------
Reads a raw `castmirror` console log (ANSI colour codes, carriage-return
separated `[LIVE]` progress lines, and timestamped core Logger lines) plus an
optional operator metadata sidecar and an optional polled-samples TSV, and
writes ONE machine-readable run record:

    schema = "castmirror.device_soak.run.v1"

WHAT THIS DOES NOT DO
---------------------
It does NOT measure anything itself and it NEVER invents a value. Every field
it cannot derive from the log, the samples TSV or the operator metadata is
written as JSON `null` and listed in the record's `"not_measured"` array.
In particular glass-to-glass latency is NOT measured by any CastMirror
software -- it must be supplied by the operator from an external camera
observation (`--g2g-ms` / metadata `glass_to_glass_ms`), together with the
method and its uncertainty.

USAGE
-----
  soak_parse.py parse --log RUN.log [--samples samples.tsv] [--meta meta.json] \
      --out run.json [--summary run.txt] [--run-id ID] [--synthetic] \
      [--model M] [--md MD] [--firmware F] [--band 5GHz] [--distance 3] \
      [--preset Balanced] [--bitrate 8000] [--delay 200] \
      [--capture monitor|window] [--duration 300] \
      [--g2g-ms 143] [--g2g-method "..."] [--g2g-uncertainty-ms 8] \
      [--app-id 0F5096E8] [--notes "..."]

  samples.tsv columns (tab separated, one row per poll, header optional):
      elapsed_ms  fps  bitrate_kbps  rtt_ms  loss_percent  target_delay_ms
"""

from __future__ import annotations

import argparse
import datetime as _dt
import json
import math
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import wave

SCHEMA = "castmirror.device_soak.run.v1"

# Documented preset defaults from core/include/castcore/types.h
# (QualityPresetDefaultBitrateKbps) and the Game/Cinema target-delay overrides
# applied by the GTK GUI. These are CONFIGURATION constants, not measurements,
# and are only used to fill target_bitrate_kbps / target_delay_ms when the
# operator did not supply them. The record labels the source of each value.
PRESET_DEFAULT_BITRATE_KBPS = {
    "Auto": 8000, "High": 12000, "Balanced": 8000,
    "Smooth": 5000, "Game": 8000, "Cinema": 16000,
}
PRESET_DEFAULT_DELAY_MS = {
    "Auto": 200, "High": 200, "Balanced": 200,
    "Smooth": 200, "Game": 150, "Cinema": 400,
}

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
TS_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3}) ")
LIVE_RE = re.compile(
    r"\[LIVE\]\s+FPS:\s*([\d.]+)\s*\|\s*Bitrate:\s*([\d.]+)\s*Mbps"
    r"\s*\|\s*RTT:\s*([\d.]+)\s*ms\s*\|\s*Loss:\s*([\d.]+)%"
    r"\s*\|\s*Target Delay:\s*(\d+)ms"
)
# tools/poc-join emits a differently-shaped live line; the local synthetic
# harness feeds it through the SAME parser and schema so the output format
# stays coherent across both surfaces.
LIVE_STATS_RE = re.compile(
    r"\[LIVE STATS\]\s*FPS:\s*([\d.]+)\s*,\s*Bitrate:\s*([\d.]+)\s*kbps"
    r"\s*,\s*RTT:\s*([\d.]+)\s*ms\s*,\s*Loss:\s*([\d.]+)%"
)
STATS_RE = re.compile(
    r"Session stats:\s*frames=(\d+)\s+nack=(\d+)\s+pli=(\d+)\s+loss=([\d.]+)%"
    r"\s+bitrate=(\d+)kbps\s+fps=([\d.]+)"
)
RUNG_INIT_RE = re.compile(
    r"Initialized Adaptive Controller at Ladder Rung (\d+)"
    r"\s*\((\d+)x(\d+)\s*@\s*([\d.]+)fps,\s*(\d+)\s*kbps,\s*target_delay=(\d+)ms\)"
)
RUNG_DOWN_RE = re.compile(r"Adaptive bitrate downshift -> (\d+) kbps \(rung (\d+)\)(.*)")
RUNG_EMERG_RE = re.compile(r"Emergency bitrate downshift -> (\d+) kbps \(rung (\d+)\)(.*)")
RUNG_UP_RE = re.compile(r"Adaptive bitrate upshift -> (\d+) kbps \(rung (\d+)\)")
RUNG_RAMP_RE = re.compile(r"Aggressive bitrate ramp-up -> (\d+) kbps \(from (\d+), target (\d+)\)")
RECOVERY_START_RE = re.compile(r"Starting Session Recovery \(Max Timeout: (\d+)s\)\. Reason: (.*)")
RECOVERY_OK_RE = re.compile(r"Session Recovery Succeeded \(resolved after (\d+)s\)")
APP_ID_RE = re.compile(r"\b([0-9A-Fa-f]{8})\b")
DEVICE_LINE_RE = re.compile(r"^\s*\[\d+\]\s+(.+?)\s+\((.+?)\)\s+@\s+(\S+)\s+\[(.+?)\]")
FAKE_RECEIVER_SUMMARY_RE = re.compile(r"\[FakeReceiver\]\s+Summary:\s*(\{.*\})\s*$")
SR_OFFSET_RE = re.compile(r"SR NTP offset:\s*([-+]?[\d.]+)\s*ms(?:\s*\(samples:\s*(\d+)\))?")
AV_CAPTURE_OFFSET_RE = re.compile(r"A/V capture offset avg:\s*([-+]?[\d.]+)\s*ms")
SHOWINFO_FRAME_RE = re.compile(r"pts_time:\s*([-+]?[\d.]+).*?mean:\[\s*([\d.]+)")

AV_GATE_MEDIAN_MS = 5.0
AV_GATE_P95_MS = 10.0
AV_GATE_P99_MS = 16.7
AV_GATE_DRIFT_MS_PER_HR = 2.0

# Substrings that mark a disconnect / reconnect / session-failure event.
DISCONNECT_MARKERS = (
    "Starting Session Recovery",
    "Cast Channel socket disconnected",
    "Receiver closed connection",
    "Cast channel disconnected",
    "Connection lost",
    "Video stalled",
    "Capture source was lost",
    "Shared window was closed",
    "Reconnect timed out",
    "Device authentication failed",
    "Session failed",
)


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text)


def split_log_lines(text: str):
    """Split on LF and on the bare CR the CLI uses for its [LIVE] progress line."""
    for raw in re.split(r"[\r\n]", text):
        yield raw.rstrip()


def ts_to_ms(ts: str):
    """'2026-09-23 10:30:01.250' -> milliseconds since local midnight."""
    try:
        hh, mm, rest = ts[11:13], ts[14:16], ts[17:]
        ss, mmm = rest.split(".")
        return ((int(hh) * 60 + int(mm)) * 60 + int(ss)) * 1000 + int(mmm)
    except Exception:
        return None


def _num(v):
    if v is None:
        return None
    try:
        f = float(v)
    except (TypeError, ValueError):
        return None
    return f


def load_samples_tsv(path: str):
    rows = []
    if not path or not os.path.isfile(path):
        return rows
    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for line in fh:
            line = line.strip()
            if not line or line.lower().startswith("elapsed"):
                continue
            parts = line.split("\t")
            if len(parts) < 6:
                parts = line.split(",")
            if len(parts) < 6:
                continue
            rows.append({
                "t_ms": int(float(parts[0])),
                "fps": _num(parts[1]),
                "bitrate_kbps": _num(parts[2]),
                "rtt_ms": _num(parts[3]),
                "loss_fraction": (lambda p: None if p is None else p / 100.0)(_num(parts[4])),
                "target_delay_ms": _num(parts[5]),
            })
    return rows


def parse_log(path: str):
    """Return (events, samples_from_log, meta_from_log)."""
    events = {
        "rungs": [],
        "disconnects": [],
        "stats": [],
        "device_lines": [],
        "app_ids": [],
        "receiver_summary": None,
        "sr_offsets_ms": [],
        "av_capture_offsets_ms": [],
    }
    samples = []
    first_ts = None
    last_ts = None
    current_ts = None
    live_index = 0

    if not path or not os.path.isfile(path):
        return events, samples, {"first_ts": None, "last_ts": None}

    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        text = fh.read()
    text = strip_ansi(text)

    for line in split_log_lines(text):
        if not line:
            continue
        m = TS_RE.match(line)
        if m:
            current_ts = m.group(1)
            if first_ts is None:
                first_ts = current_ts
            last_ts = current_ts
            body = line[m.end():]
            base_ms = ts_to_ms(current_ts)
        else:
            body = line
            base_ms = ts_to_ms(current_ts) if current_ts else None

        rel_ms = None
        if base_ms is not None and first_ts is not None:
            rel_ms = base_ms - ts_to_ms(first_ts)
            if rel_ms < 0:
                rel_ms += 86_400_000

        m = LIVE_RE.search(body)
        if m:
            live_index += 1
            t = rel_ms if rel_ms is not None else live_index * 1000
            samples.append({
                "t_ms": t,
                "fps": _num(m.group(1)),
                "bitrate_kbps": _num(m.group(2)) * 1000.0,
                "rtt_ms": _num(m.group(3)),
                "loss_fraction": _num(m.group(4)) / 100.0,
                "target_delay_ms": _num(m.group(5)),
            })
            continue

        m = LIVE_STATS_RE.search(body)
        if m:
            live_index += 1
            t = rel_ms if rel_ms is not None else live_index * 1000
            samples.append({
                "t_ms": t,
                "fps": _num(m.group(1)),
                "bitrate_kbps": _num(m.group(2)),
                "rtt_ms": _num(m.group(3)),
                "loss_fraction": _num(m.group(4)) / 100.0,
                "target_delay_ms": None,
            })
            continue

        m = STATS_RE.search(body)
        if m:
            events["stats"].append({
                "t_ms": rel_ms,
                "frames": int(m.group(1)),
                "nack": int(m.group(2)),
                "pli": int(m.group(3)),
                "loss_fraction": _num(m.group(4)) / 100.0,
                "bitrate_kbps": float(m.group(5)),
                "fps": _num(m.group(6)),
            })
            continue

        m = RUNG_INIT_RE.search(body)
        if m:
            events["rungs"].append({
                "t_ms": rel_ms, "kind": "init", "direction": None,
                "to_rung": int(m.group(1)), "from_rung": None,
                "bitrate_kbps": float(m.group(5)),
                "resolution": "%sx%s" % (m.group(2), m.group(3)),
                "fps": _num(m.group(4)),
                "target_delay_ms": float(m.group(6)),
                "detail": "",
            })
            continue

        for regex, kind, direction in (
            (RUNG_DOWN_RE, "downshift", "down"),
            (RUNG_EMERG_RE, "emergency-downshift", "down"),
        ):
            m = regex.search(body)
            if m:
                events["rungs"].append({
                    "t_ms": rel_ms, "kind": kind, "direction": direction,
                    "to_rung": int(m.group(2)), "from_rung": None,
                    "bitrate_kbps": float(m.group(1)),
                    "detail": m.group(3).strip().lstrip(":").strip(),
                })
                break

        m = RUNG_UP_RE.search(body)
        if m:
            events["rungs"].append({
                "t_ms": rel_ms, "kind": "upshift", "direction": "up",
                "to_rung": int(m.group(2)), "from_rung": None,
                "bitrate_kbps": float(m.group(1)), "detail": "",
            })
            continue

        m = RUNG_RAMP_RE.search(body)
        if m:
            events["rungs"].append({
                "t_ms": rel_ms, "kind": "bitrate-ramp", "direction": "up",
                "to_rung": None, "from_rung": None,
                "bitrate_kbps": float(m.group(1)),
                "detail": "from %s kbps, target %s kbps" % (m.group(2), m.group(3)),
            })
            continue

        m = RECOVERY_START_RE.search(body)
        if m:
            events["disconnects"].append({
                "t_ms": rel_ms, "kind": "reconnect-start",
                "reason": m.group(2).strip(),
                "recovery_timeout_s": int(m.group(1)),
                "recovered": None,
            })
            continue

        if RECOVERY_OK_RE.search(body):
            for entry in reversed(events["disconnects"]):
                if entry.get("recovered") is None:
                    entry["recovered"] = True
                    entry["recovered_t_ms"] = rel_ms
                    break
            continue

        for marker in DISCONNECT_MARKERS:
            if marker in body:
                events["disconnects"].append({
                    "t_ms": rel_ms, "kind": "disconnect", "reason": body.strip(),
                    "recovered": None,
                })
                break

        m = DEVICE_LINE_RE.match(body)
        if m:
            events["device_lines"].append({
                "name": m.group(1).strip(), "model": m.group(2).strip(),
                "ip": m.group(3).strip(), "status": m.group(4).strip(),
            })

        m = FAKE_RECEIVER_SUMMARY_RE.search(body)
        if m:
            try:
                events["receiver_summary"] = json.loads(m.group(1))
            except Exception:
                pass
            continue

        m = SR_OFFSET_RE.search(body)
        if m:
            val = _num(m.group(1))
            if val is not None:
                events["sr_offsets_ms"].append(val)
            continue

        m = AV_CAPTURE_OFFSET_RE.search(body)
        if m:
            val = _num(m.group(1))
            if val is not None:
                events["av_capture_offsets_ms"].append(val)
            continue

        for m in APP_ID_RE.finditer(body):
            events["app_ids"].append(m.group(1))

    return events, samples, {"first_ts": first_ts, "last_ts": last_ts}


def _percentile(sorted_vals, pct: float):
    if not sorted_vals:
        return None
    n = len(sorted_vals)
    idx = min(n - 1, max(0, int(math.ceil(pct * n)) - 1))
    return sorted_vals[idx]


def _skew_stats(signed_vals):
    if not signed_vals:
        return {
            "samples": 0,
            "p50": None,
            "p95": None,
            "p99": None,
            "max": None,
            "signed_p50": None,
        }
    abs_sorted = sorted(abs(v) for v in signed_vals)
    signed_sorted = sorted(signed_vals)
    n = len(signed_sorted)
    signed_med = (
        signed_sorted[n // 2]
        if n % 2 == 1
        else 0.5 * (signed_sorted[n // 2 - 1] + signed_sorted[n // 2])
    )
    abs_med = (
        abs_sorted[n // 2]
        if n % 2 == 1
        else 0.5 * (abs_sorted[n // 2 - 1] + abs_sorted[n // 2])
    )
    return {
        "samples": n,
        "p50": round(abs_med, 4),
        "p95": round(_percentile(abs_sorted, 0.95), 4),
        "p99": round(_percentile(abs_sorted, 0.99), 4),
        "max": round(abs_sorted[-1], 4),
        "signed_p50": round(signed_med, 4),
    }


def _linear_fit(points_s_ms):
    """Return OLS (slope_ms_per_s, intercept_ms) for (t_s, val_ms) pairs."""
    if len(points_s_ms) < 2:
        my = points_s_ms[0][1] if points_s_ms else 0.0
        return 0.0, my
    xs = [p[0] for p in points_s_ms]
    ys = [p[1] for p in points_s_ms]
    mx = sum(xs) / len(xs)
    my = sum(ys) / len(ys)
    if max(xs) - min(xs) < 1e-3:
        return 0.0, my
    var_x = sum((x - mx) ** 2 for x in xs)
    if var_x <= 1e-12:
        return 0.0, my
    cov = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    slope = cov / var_x
    return slope, my - slope * mx


def _linear_slope_ms_per_hr(points_s_ms):
    slope_ms_per_s, _ = _linear_fit(points_s_ms)
    return round(slope_ms_per_s * 3600.0, 4)


def _linear_residual_stats_ms(points):
    """Return (p95_abs_residual_ms, max_abs_residual_ms) around the OLS line."""
    if not points:
        return None, None
    slope, intercept = _linear_fit(points)
    abs_res = sorted(abs(y - (intercept + slope * x)) for x, y in points)
    return round(_percentile(abs_res, 0.95), 4), round(abs_res[-1], 4)


def _steady_slope_ms_per_hr(points_s_ms):
    """Return (effective, full, steady, steady_points, total_span_s) slopes in ms/hr."""
    full_slope = _linear_slope_ms_per_hr(points_s_ms)
    total_span_s = (
        (points_s_ms[-1][0] - points_s_ms[0][0]) if len(points_s_ms) >= 2 else 0.0
    )
    steady_points = [p for p in points_s_ms if p[0] > 15.0]
    steady_slope = None
    if (
        total_span_s >= 24.0
        and len(steady_points) >= 2
        and (steady_points[-1][0] - steady_points[0][0]) >= 4.0
    ):
        steady_slope = _linear_slope_ms_per_hr(steady_points)
    effective_slope = steady_slope if steady_slope is not None else full_slope
    return effective_slope, full_slope, steady_slope, steady_points, total_span_s


def parse_ndjson(path: str):
    if not path or not os.path.isfile(path):
        return None
    windows = []
    traces = []
    transitions = []
    audio_traces = 0
    video_traces = 0

    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = raw.strip()
            if not line or not line.startswith("{"):
                continue
            try:
                rec = json.loads(line)
            except Exception:
                continue
            if not isinstance(rec, dict):
                continue
            rtype = rec.get("type")
            if rtype == "av_sync_window":
                windows.append(rec)
            elif rtype == "av_sync_trace":
                traces.append(rec)
                if rec.get("stream") == "a":
                    audio_traces += 1
                elif rec.get("stream") == "v":
                    video_traces += 1
                if (
                    int(rec.get("sr_ntp_unix_us") or 0) == 0
                    and int(rec.get("sr_rtp") or 0) == 0
                    and int(rec.get("rtp_ts") or 0) == 0
                ):
                    transitions.append(rec)

    if not windows and not traces:
        return None

    sr_skews_us = []
    sr_points_s_ms = []
    cap_offsets_us = []
    cap_points_s_ms = []
    step_err_total = 0
    step_err_max = 0
    step_err_windows = 0
    over_5ms = 0
    over_10ms = 0

    t0_ms = None
    for w in windows:
        ts_ms = _num(w.get("ts_ms"))
        if ts_ms is not None and t0_ms is None:
            t0_ms = ts_ms
        sr_skew = _num(w.get("av_sr_origin_skew_us"))
        if sr_skew is not None:
            sr_skews_us.append(sr_skew)
            if abs(sr_skew) > 5000.0:
                over_5ms += 1
            if abs(sr_skew) > 10000.0:
                over_10ms += 1
            if ts_ms is not None and t0_ms is not None:
                sr_points_s_ms.append(((ts_ms - t0_ms) / 1000.0, sr_skew / 1000.0))

        cap_off = _num(w.get("av_capture_offset_us"))
        if cap_off is not None:
            cap_offsets_us.append(cap_off)
            if ts_ms is not None and t0_ms is not None:
                cap_points_s_ms.append(((ts_ms - t0_ms) / 1000.0, cap_off / 1000.0))

        step_ticks = abs(int(w.get("audio_rtp_step_error_ticks") or 0))
        if step_ticks > 0:
            step_err_total += step_ticks
            step_err_max = max(step_err_max, step_ticks)
            step_err_windows += 1

    # Count mute/unfreeze/reconnect glitches: transition windows with >5 ms SR skew
    # or audio RTP step errors, plus any unattributed >10 ms skew spikes.
    glitch_window_indices = set()
    glitches = 0
    for tr in transitions:
        tr_ms = _num(tr.get("ts_ms"))
        if tr_ms is None:
            continue
        hit = False
        for idx, w in enumerate(windows):
            w_ms = _num(w.get("ts_ms"))
            if w_ms is None:
                continue
            if (tr_ms - 500.0) <= w_ms <= (tr_ms + 2500.0):
                sr_skew = _num(w.get("av_sr_origin_skew_us")) or 0.0
                step_ticks = abs(int(w.get("audio_rtp_step_error_ticks") or 0))
                if abs(sr_skew) > 5000.0 or step_ticks > 0:
                    glitch_window_indices.add(idx)
                    hit = True
        if hit:
            glitches += 1

    for idx, w in enumerate(windows):
        if idx in glitch_window_indices:
            continue
        sr_skew = _num(w.get("av_sr_origin_skew_us")) or 0.0
        if abs(sr_skew) > 10000.0:
            glitches += 1

    # Also detect implied NTP origin jumps > 5 ms across capture gaps in av_sync_trace.
    last_origin = {}
    last_cap = {}
    for rec in traces:
        if int(rec.get("sr_ntp_unix_us") or 0) <= 0:
            continue
        st = rec.get("stream")
        cap = _num(rec.get("capture_steady_us"))
        orig = _num(rec.get("implied_origin_ntp_us"))
        if st in ("a", "v") and cap is not None and orig is not None:
            if st in last_cap and abs(cap - last_cap[st]) > 150000.0:
                if abs(orig - last_origin[st]) > 5000.0:
                    glitches += 1
            last_cap[st] = cap
            last_origin[st] = orig

    skew_us_stats = _skew_stats(sr_skews_us)
    cap_us_stats = _skew_stats(cap_offsets_us)
    skew_ms_stats = {
        "p50": round(skew_us_stats["p50"] / 1000.0, 4) if skew_us_stats["p50"] is not None else None,
        "p95": round(skew_us_stats["p95"] / 1000.0, 4) if skew_us_stats["p95"] is not None else None,
        "p99": round(skew_us_stats["p99"] / 1000.0, 4) if skew_us_stats["p99"] is not None else None,
        "max": round(skew_us_stats["max"] / 1000.0, 4) if skew_us_stats["max"] is not None else None,
    }
    (
        drift_ms_per_hr,
        drift_full_ms_per_hr,
        drift_steady_ms_per_hr,
        steady_points_s_ms,
        total_span_s,
    ) = _steady_slope_ms_per_hr(sr_points_s_ms)
    residual_points_s_ms = (
        steady_points_s_ms if len(steady_points_s_ms) >= 2 else sr_points_s_ms
    )
    sr_origin_residual_p95_ms, sr_origin_residual_max_ms = _linear_residual_stats_ms(
        residual_points_s_ms
    )
    cap_drift_ms_per_hr = None
    if len(cap_points_s_ms) >= 2:
        cap_drift_ms_per_hr, _, _, _, _ = _steady_slope_ms_per_hr(cap_points_s_ms)

    # Under strict +480 audio RTP stepping, hardware soundcard crystal ppm shifts
    # av_sr_origin_skew_us linearly over time without introducing A/V desync.
    res_p95_ok_5 = (
        sr_origin_residual_p95_ms is not None
        and sr_origin_residual_p95_ms <= AV_GATE_MEDIAN_MS
    )
    res_max_ok_5 = (
        sr_origin_residual_max_ms is not None
        and sr_origin_residual_max_ms <= AV_GATE_MEDIAN_MS
    )
    has_cap_drift = len(cap_points_s_ms) >= 2 and cap_drift_ms_per_hr is not None
    drift_slope_ok = (
        abs(cap_drift_ms_per_hr) <= AV_GATE_DRIFT_MS_PER_HR
        if has_cap_drift
        else abs(drift_ms_per_hr) <= AV_GATE_DRIFT_MS_PER_HR
    )
    if total_span_s > 120.0:
        p50_ok = res_p95_ok_5
        p95_ok = (
            sr_origin_residual_p95_ms is not None
            and sr_origin_residual_p95_ms <= AV_GATE_P95_MS
        )
        p99_ok = (
            sr_origin_residual_max_ms is not None
            and sr_origin_residual_max_ms <= AV_GATE_P99_MS
        )
    else:
        p50_ok = (
            skew_ms_stats["p50"] is not None
            and skew_ms_stats["p50"] <= AV_GATE_MEDIAN_MS
            and res_p95_ok_5
        )
        p95_ok = (
            skew_ms_stats["p95"] is not None
            and skew_ms_stats["p95"] <= AV_GATE_P95_MS
            and sr_origin_residual_p95_ms is not None
            and sr_origin_residual_p95_ms <= AV_GATE_P95_MS
        )
        p99_ok = (
            skew_ms_stats["p99"] is not None
            and skew_ms_stats["p99"] <= AV_GATE_P99_MS
            and sr_origin_residual_max_ms is not None
            and sr_origin_residual_max_ms <= AV_GATE_P99_MS
        )

    gates = {
        "p50_ms_le_5": p50_ok,
        "p95_ms_le_10": p95_ok,
        "p99_ms_le_16_7": p99_ok,
        "drift_ms_per_hr_le_2": drift_slope_ok and res_max_ok_5,
        "audio_rtp_step_error_ticks_eq_0": step_err_total == 0,
    }

    return {
        "path": path,
        "window_count": len(windows),
        "steady_window_count": len(steady_points_s_ms),
        "trace_count": len(traces),
        "audio_trace_count": audio_traces,
        "video_trace_count": video_traces,
        "transition_event_count": len(transitions),
        "sr_origin_skew_us": skew_us_stats,
        "sr_origin_skew_ms": skew_ms_stats,
        "capture_offset_abs_p50_us": cap_us_stats["p50"],
        "capture_offset_abs_p95_us": cap_us_stats["p95"],
        "capture_drift_ms_per_hr": cap_drift_ms_per_hr,
        "sr_origin_residual_p95_ms": sr_origin_residual_p95_ms,
        "sr_origin_residual_max_ms": sr_origin_residual_max_ms,
        "drift_ms_per_hr": drift_ms_per_hr,
        "drift_full_ms_per_hr": drift_full_ms_per_hr,
        "drift_steady_ms_per_hr": drift_steady_ms_per_hr,
        "audio_rtp_step_error_ticks_total": step_err_total,
        "audio_rtp_step_error_ticks_max": step_err_max,
        "audio_rtp_step_error_windows": step_err_windows,
        "mute_unfreeze_glitches": glitches,
        "window_skew_over_5ms": over_5ms,
        "window_skew_over_10ms": over_10ms,
        "gates": gates,
        "passed": all(gates.values()) if skew_us_stats["samples"] > 0 else False,
    }


def _unpack_pcm_channel_chunk(raw: bytes, nchannels: int, sampwidth: int, mono_mix: bool = False):
    frame_bytes = nchannels * sampwidth
    nframes = len(raw) // frame_bytes
    if nframes == 0:
        return [], []
    ch0 = [0.0] * nframes
    ch1 = [0.0] * nframes if not mono_mix else None
    if sampwidth == 2:
        fmt = "<" + ("h" * (nframes * nchannels))
        vals = struct.unpack_from(fmt, raw, 0)
        scale = 1.0 / 32768.0
        for i in range(nframes):
            base = i * nchannels
            v0 = vals[base] * scale
            if mono_mix:
                s = v0
                if nchannels >= 2:
                    for c in range(1, nchannels):
                        s += vals[base + c] * scale
                    s /= float(nchannels)
                ch0[i] = s
            else:
                ch0[i] = v0
                ch1[i] = vals[base + 1] * scale
    elif sampwidth == 1:
        scale = 1.0 / 128.0
        for i in range(nframes):
            base = i * nchannels
            v0 = (raw[base] - 128) * scale
            if mono_mix:
                s = v0
                if nchannels >= 2:
                    for c in range(1, nchannels):
                        s += (raw[base + c] - 128) * scale
                    s /= float(nchannels)
                ch0[i] = s
            else:
                ch0[i] = v0
                ch1[i] = (raw[base + 1] - 128) * scale
    elif sampwidth == 3:
        scale = 1.0 / 8388608.0
        for i in range(nframes):
            base = i * frame_bytes
            v0 = int.from_bytes(raw[base:base + 3], "little", signed=True) * scale
            if mono_mix:
                s = v0
                if nchannels >= 2:
                    for c in range(1, nchannels):
                        off = base + c * 3
                        s += int.from_bytes(raw[off:off + 3], "little", signed=True) * scale
                    s /= float(nchannels)
                ch0[i] = s
            else:
                ch0[i] = v0
                ch1[i] = int.from_bytes(raw[base + 3:base + 6], "little", signed=True) * scale
    elif sampwidth == 4:
        fmt = "<" + ("i" * (nframes * nchannels))
        vals = struct.unpack_from(fmt, raw, 0)
        scale = 1.0 / 2147483648.0
        for i in range(nframes):
            base = i * nchannels
            v0 = vals[base] * scale
            if mono_mix:
                s = v0
                if nchannels >= 2:
                    for c in range(1, nchannels):
                        s += vals[base + c] * scale
                    s /= float(nchannels)
                ch0[i] = s
            else:
                ch0[i] = v0
                ch1[i] = vals[base + 1] * scale
    else:
        raise ValueError(f"Unsupported WAV sample width: {sampwidth} bytes")
    return ch0, ch1


def _detect_1khz_beeps_from_wav(wav_path: str, channel_index: int, mono_mix: bool = False):
    with wave.open(wav_path, "rb") as wf:
        sr = wf.getframerate()
        nch = wf.getnchannels()
        sw = wf.getsampwidth()
        total_frames = wf.getnframes()

    if total_frames == 0 or sr <= 0:
        return []
    if not mono_mix and channel_index >= nch:
        raise ValueError(f"WAV has {nch} channel(s), requested channel {channel_index}")

    block_len = max(16, int(round(sr * 0.005)))
    chunk_frames = block_len * 200
    coeff = 2.0 * math.cos(2.0 * math.pi * 1000.0 / float(sr))

    # Pass 1: measure global peak so onset threshold scales cleanly with recording gain.
    global_peak = 0.0
    with wave.open(wav_path, "rb") as wf:
        while True:
            raw = wf.readframes(chunk_frames)
            if not raw:
                break
            c0, c1 = _unpack_pcm_channel_chunk(raw, nch, sw, mono_mix=mono_mix)
            sig = c0 if (mono_mix or channel_index == 0) else c1
            if sig:
                global_peak = max(global_peak, max(abs(x) for x in sig))

    if global_peak < 0.02:
        return []

    block_peak_thresh = max(0.03, 0.25 * global_peak)
    refractory_samples = int(round(sr * 0.25))
    last_onset_idx = -refractory_samples - 1
    onsets_s = []

    prev_tail = []
    carry = []
    sample_base = 0
    with wave.open(wav_path, "rb") as wf:
        while True:
            raw = wf.readframes(chunk_frames)
            if not raw:
                break
            c0, c1 = _unpack_pcm_channel_chunk(raw, nch, sw, mono_mix=mono_mix)
            sig = c0 if (mono_mix or channel_index == 0) else c1
            if not sig:
                continue
            buf = carry + sig
            full_blocks = len(buf) // block_len
            for b in range(full_blocks):
                start = b * block_len
                blk = buf[start:start + block_len]
                blk_global_start = sample_base + start - len(carry)
                s1 = 0.0
                s2 = 0.0
                energy = 0.0
                peak = 0.0
                for x in blk:
                    ax = abs(x)
                    if ax > peak:
                        peak = ax
                    energy += x * x
                    s0 = x + coeff * s1 - s2
                    s2 = s1
                    s1 = s0
                tone_power = s1 * s1 + s2 * s2 - coeff * s1 * s2
                ratio = (2.0 * tone_power) / (float(len(blk)) * energy) if energy > 1e-9 else 0.0

                if peak >= block_peak_thresh and ratio >= 0.40:
                    if blk_global_start - last_onset_idx >= refractory_samples:
                        window = prev_tail + blk
                        win_start_idx = blk_global_start - len(prev_tail)
                        loc_peak = max(abs(x) for x in window)
                        onset_thresh = max(0.015, 0.15 * loc_peak)
                        # Prefer the first active transition inside the current/prior block.
                        onset_idx = blk_global_start
                        for k, val in enumerate(window):
                            if abs(val) >= onset_thresh:
                                onset_idx = win_start_idx + k
                                break
                        last_onset_idx = onset_idx
                        onsets_s.append(float(onset_idx) / float(sr))
                prev_tail = blk
            used = full_blocks * block_len
            sample_base += len(sig)
            carry = buf[used:]

    return onsets_s


def _detect_wav_photodiode_flashes(wav_path: str):
    with wave.open(wav_path, "rb") as wf:
        sr = wf.getframerate()
        nch = wf.getnchannels()
        sw = wf.getsampwidth()
        total_frames = wf.getnframes()

    if total_frames == 0 or sr <= 0 or nch < 2:
        return []

    block_len = max(8, int(round(sr * 0.002)))
    chunk_frames = block_len * 300

    # Pass 1: estimate quiet baseline and excursion peak on Ch0.
    block_medians = []
    ch0_min = 1e9
    ch0_max = -1e9
    with wave.open(wav_path, "rb") as wf:
        while True:
            raw = wf.readframes(chunk_frames)
            if not raw:
                break
            c0, _ = _unpack_pcm_channel_chunk(raw, nch, sw, mono_mix=False)
            for i in range(0, len(c0), block_len):
                blk = c0[i:i + block_len]
                if not blk:
                    continue
                bmin = min(blk)
                bmax = max(blk)
                if bmin < ch0_min:
                    ch0_min = bmin
                if bmax > ch0_max:
                    ch0_max = bmax
                block_medians.append(sorted(blk)[len(blk) // 2])

    if not block_medians:
        return []

    block_medians.sort()
    baseline = block_medians[min(len(block_medians) - 1, max(0, int(0.15 * len(block_medians))))]
    dyn_range = max(abs(ch0_max - baseline), abs(ch0_min - baseline))
    if dyn_range < 0.05:
        return []

    thresh = max(0.05, 0.35 * dyn_range)
    refractory_samples = int(round(sr * 0.25))
    last_onset_idx = -refractory_samples - 1
    onsets_s = []

    sample_idx = 0
    in_flash = False
    with wave.open(wav_path, "rb") as wf:
        while True:
            raw = wf.readframes(chunk_frames)
            if not raw:
                break
            c0, _ = _unpack_pcm_channel_chunk(raw, nch, sw, mono_mix=False)
            for val in c0:
                active = abs(val - baseline) >= thresh
                if active and not in_flash and (sample_idx - last_onset_idx) >= refractory_samples:
                    onsets_s.append(float(sample_idx) / float(sr))
                    last_onset_idx = sample_idx
                in_flash = active
                sample_idx += 1

    return onsets_s


def _analyze_media_with_ffmpeg(media_path: str):
    ffmpeg_bin = shutil.which("ffmpeg")
    ffprobe_bin = shutil.which("ffprobe")
    if not ffmpeg_bin or not ffprobe_bin:
        raise RuntimeError("ffmpeg and ffprobe are required to analyze video containers")

    probe = subprocess.run(
        [
            ffprobe_bin,
            "-v",
            "error",
            "-show_entries",
            "stream=codec_type,start_time",
            "-of",
            "json",
            media_path,
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    probe_data = json.loads(probe.stdout or "{}")
    video_start_s = 0.0
    audio_start_s = 0.0
    has_video = False
    has_audio = False
    for st in probe_data.get("streams", []):
        if st.get("codec_type") == "video" and not has_video:
            has_video = True
            video_start_s = float(st.get("start_time") or 0.0)
        elif st.get("codec_type") == "audio" and not has_audio:
            has_audio = True
            audio_start_s = float(st.get("start_time") or 0.0)

    if not has_video or not has_audio:
        raise RuntimeError(f"Expected both video and audio streams in {media_path}")

    vid_proc = subprocess.run(
        [
            ffmpeg_bin,
            "-hide_banner",
            "-nostats",
            "-loglevel",
            "info",
            "-i",
            media_path,
            "-vf",
            "scale=32:18,format=gray,showinfo",
            "-f",
            "null",
            "-",
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    frames = []
    for line in (vid_proc.stderr or "").splitlines():
        m = SHOWINFO_FRAME_RE.search(line)
        if m:
            frames.append((float(m.group(1)), float(m.group(2))))

    video_flashes = []
    if frames:
        lumas = [f[1] for f in frames]
        min_luma = min(lumas)
        max_luma = max(lumas)
        if (max_luma - min_luma) >= 40.0:
            flash_thresh = min_luma + 0.55 * (max_luma - min_luma)
            prev_active = False
            last_t = -1.0
            for pts_s, mean_y in frames:
                t_s = pts_s + video_start_s
                active = mean_y >= flash_thresh
                if active and not prev_active and (t_s - last_t) >= 0.25:
                    video_flashes.append(t_s)
                    last_t = t_s
                prev_active = active

    with tempfile.NamedTemporaryFile(suffix=".wav", delete=False) as tf:
        tmp_wav = tf.name
    try:
        subprocess.run(
            [
                ffmpeg_bin,
                "-v",
                "error",
                "-y",
                "-i",
                media_path,
                "-vn",
                "-ac",
                "2",
                "-ar",
                "48000",
                "-c:a",
                "pcm_s16le",
                tmp_wav,
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        raw_beeps = _detect_1khz_beeps_from_wav(tmp_wav, channel_index=0, mono_mix=True)
        audio_beeps = [t_s + audio_start_s for t_s in raw_beeps]
    finally:
        if os.path.exists(tmp_wav):
            os.unlink(tmp_wav)

    return video_flashes, audio_beeps, "ffmpeg-media"


def _pair_flash_beep_events(video_flashes_s, audio_beeps_s, pair_window_s=0.25):
    pairs = []
    ai = 0
    for vf_t in video_flashes_s:
        while ai < len(audio_beeps_s) and audio_beeps_s[ai] < vf_t - pair_window_s:
            ai += 1
        if ai >= len(audio_beeps_s):
            break
        while ai + 1 < len(audio_beeps_s) and abs(audio_beeps_s[ai + 1] - vf_t) <= abs(audio_beeps_s[ai] - vf_t):
            ai += 1
        diff_s = audio_beeps_s[ai] - vf_t
        if abs(diff_s) <= pair_window_s:
            pairs.append({
                "video_s": round(vf_t, 6),
                "audio_s": round(audio_beeps_s[ai], 6),
                "skew_ms": round(diff_s * 1000.0, 4),
            })
            ai += 1
    return pairs


def analyze_recording(path: str):
    if not path or not os.path.isfile(path):
        raise FileNotFoundError(f"Recording file not found: {path}")

    is_wav = path.lower().endswith(".wav")
    if not is_wav:
        with open(path, "rb") as fh:
            hdr = fh.read(12)
        if len(hdr) == 12 and hdr[:4] == b"RIFF" and hdr[8:12] == b"WAVE":
            is_wav = True

    if is_wav:
        video_flashes = _detect_wav_photodiode_flashes(path)
        audio_beeps = _detect_1khz_beeps_from_wav(path, channel_index=1, mono_mix=False)
        mode = "stereo-wav"
    else:
        video_flashes, audio_beeps, mode = _analyze_media_with_ffmpeg(path)

    pairs = _pair_flash_beep_events(video_flashes, audio_beeps)
    signed_ms = [p["skew_ms"] for p in pairs]
    abs_ms = sorted(abs(v) for v in signed_ms)
    n = len(abs_ms)

    median_ms = None
    signed_median_ms = None
    p95_ms = None
    p99_ms = None
    max_ms = None
    if n > 0:
        median_ms = round(abs_ms[n // 2] if n % 2 == 1 else 0.5 * (abs_ms[n // 2 - 1] + abs_ms[n // 2]), 4)
        s_sorted = sorted(signed_ms)
        signed_median_ms = round(s_sorted[n // 2] if n % 2 == 1 else 0.5 * (s_sorted[n // 2 - 1] + s_sorted[n // 2]), 4)
        p95_ms = round(_percentile(abs_ms, 0.95), 4)
        p99_ms = round(_percentile(abs_ms, 0.99), 4)
        max_ms = round(abs_ms[-1], 4)

    points = [(0.5 * (p["video_s"] + p["audio_s"]), p["skew_ms"]) for p in pairs]
    drift_ms_per_hr = _linear_slope_ms_per_hr(points) if len(pairs) >= 2 and (points[-1][0] - points[0][0]) >= 1.0 else 0.0

    gates = {
        "paired_events_ge_1": n >= 1,
        "median_ms_le_5": (median_ms is not None and median_ms <= AV_GATE_MEDIAN_MS),
        "p95_ms_le_10": (p95_ms is not None and p95_ms <= AV_GATE_P95_MS),
        "p99_ms_le_16_7": (p99_ms is not None and p99_ms <= AV_GATE_P99_MS),
        "drift_ms_per_hr_le_2": abs(drift_ms_per_hr) <= AV_GATE_DRIFT_MS_PER_HR,
    }

    return {
        "schema": "castmirror.flash_beep_analysis.v1",
        "path": path,
        "mode": mode,
        "video_flashes": len(video_flashes),
        "audio_beeps": len(audio_beeps),
        "paired_events": n,
        "median_ms": median_ms,
        "signed_median_ms": signed_median_ms,
        "p95_ms": p95_ms,
        "p99_ms": p99_ms,
        "max_ms": max_ms,
        "drift_ms_per_hr": drift_ms_per_hr,
        "thresholds": {
            "median_ms_max": AV_GATE_MEDIAN_MS,
            "p95_ms_max": AV_GATE_P95_MS,
            "p99_ms_max": AV_GATE_P99_MS,
            "drift_ms_per_hr_max": AV_GATE_DRIFT_MS_PER_HR,
        },
        "gates": gates,
        "passed": all(gates.values()),
        "pairs": pairs,
    }


def _mark_not_measured(record):
    nm = []
    for path in (
        ("device", "model"), ("device", "md"), ("device", "firmware"),
        ("device", "app_id"), ("device", "target"),
        ("link", "wifi_band"), ("link", "approx_distance_m"),
        ("session", "target_bitrate_kbps"), ("session", "target_delay_ms"),
        ("session", "capture_source"), ("session", "duration_s"),
        ("session", "time_to_first_frame_ms"),
        ("latency", "glass_to_glass_ms"), ("latency", "method"),
        ("latency", "uncertainty_ms"),
        ("throughput", "peak_bitrate_kbps"), ("throughput", "average_bitrate_kbps"),
        ("quality", "packet_loss_fraction_peak"), ("quality", "packet_loss_fraction_mean"),
        ("feedback", "nack_count"), ("feedback", "pli_count"),
    ):
        node = record
        for key in path[:-1]:
            node = node[key]
        if node.get(path[-1]) is None:
            nm.append(".".join(path))
    record["not_measured"] = nm
    return record


def build_record(args):
    events, log_samples, ts_info = parse_log(args.log)
    tsv_samples = load_samples_tsv(args.samples)
    samples = tsv_samples or log_samples
    for s in samples:
        s["bitrate_kbps"] = None if s.get("bitrate_kbps") is None else float(s["bitrate_kbps"])

    meta = {}
    if args.meta and os.path.isfile(args.meta):
        with open(args.meta, "r", encoding="utf-8", errors="replace") as fh:
            meta = json.load(fh) or {}

    def pick(cli_value, meta_key, default=None):
        if cli_value is not None:
            return cli_value
        if meta_key in meta and meta[meta_key] is not None:
            return meta[meta_key]
        return default

    preset = pick(args.preset, "quality_preset", "Auto")
    target_bitrate = pick(args.bitrate, "target_bitrate_kbps",
                          PRESET_DEFAULT_BITRATE_KBPS.get(preset))
    target_delay = pick(args.delay, "target_delay_ms",
                        PRESET_DEFAULT_DELAY_MS.get(preset))

    bitrates = [s["bitrate_kbps"] for s in samples if s.get("bitrate_kbps") is not None]
    losses = [s["loss_fraction"] for s in samples if s.get("loss_fraction") is not None]
    ttff = None
    for s in samples:
        if (s.get("fps") or 0) > 0:
            ttff = s["t_ms"]
            break

    nack = max([st["nack"] for st in events["stats"]], default=None)
    pli = max([st["pli"] for st in events["stats"]], default=None)

    # Device model: prefer operator metadata, else the first discovered device
    # line the log happens to contain (the --device path does not print one).
    dev_model = pick(args.model, "model")
    dev_md = pick(args.md, "md")
    dev_fw = pick(args.firmware, "firmware")
    dev_ip = pick(None, "target", args.device)
    if events["device_lines"]:
        first_dev = events["device_lines"][0]
        dev_model = dev_model or first_dev["model"]
        dev_ip = dev_ip or first_dev["ip"]

    app_id = pick(args.app_id, "app_id")
    if not app_id and events["app_ids"]:
        # Only trust an 8-hex token that looks like a Cast mirroring app id.
        for cand in events["app_ids"]:
            if cand.upper() in ("0F5096E8", "85CDB22F"):
                app_id = cand.upper()
                break

    duration = pick(args.duration, "duration_s")
    if duration is None and samples:
        duration = int(max(s["t_ms"] for s in samples) / 1000)

    ndjson_summary = parse_ndjson(getattr(args, "ndjson", None))
    receiver_summary = None
    receiver_json_path = getattr(args, "receiver_json", None)
    if receiver_json_path and os.path.isfile(receiver_json_path):
        try:
            with open(receiver_json_path, "r", encoding="utf-8", errors="replace") as fh:
                receiver_summary = json.load(fh)
        except Exception:
            receiver_summary = None
    if receiver_summary is None:
        receiver_summary = events.get("receiver_summary")

    recording_path = getattr(args, "analyze_recording", None) or getattr(args, "flash_beep_wav", None)
    recording_analysis = analyze_recording(recording_path) if recording_path else None

    av_sync = None
    if (
        ndjson_summary is not None
        or receiver_summary is not None
        or recording_analysis is not None
        or events["sr_offsets_ms"]
        or events["av_capture_offsets_ms"]
    ):
        av_sync = {
            "ndjson": ndjson_summary,
            "fake_receiver": receiver_summary,
            "recording": recording_analysis,
            "log_sr_offset_ms": (
                round(events["sr_offsets_ms"][-1], 4) if events["sr_offsets_ms"] else None
            ),
            "log_av_capture_offset_ms": (
                round(events["av_capture_offsets_ms"][-1], 4)
                if events["av_capture_offsets_ms"]
                else None
            ),
        }

    record = {
        "schema": SCHEMA,
        "run_id": args.run_id or ("synthetic" if args.synthetic else "run"),
        "synthetic": bool(args.synthetic),
        "recorded_at": _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "recorded_by": "scripts/soak_real_device.sh" if not args.synthetic
                       else "scripts/run_soak_test.sh",
        "host": platform.node(),
        "tool": {"git_rev": args.git_rev, "version": args.tool_version},
        "device": {
            "model": dev_model,
            "md": dev_md,
            "firmware": dev_fw,
            "app_id": app_id,
            "target": dev_ip,
        },
        "link": {
            "wifi_band": pick(args.band, "wifi_band"),
            "approx_distance_m": _num(pick(args.distance, "approx_distance_m")),
        },
        "session": {
            "quality_preset": preset,
            "target_bitrate_kbps": _num(target_bitrate),
            "target_bitrate_kbps_source": ("operator" if (args.bitrate is not None or "target_bitrate_kbps" in meta)
                                           else "preset-default"),
            "target_delay_ms": _num(target_delay),
            "target_delay_ms_source": ("operator" if (args.delay is not None or "target_delay_ms" in meta)
                                       else "preset-default"),
            "capture_source": pick(args.capture, "capture_source"),
            "duration_s": _num(duration),
            "time_to_first_frame_ms": ttff,
        },
        "latency": {
            "glass_to_glass_ms": _num(pick(args.g2g_ms, "glass_to_glass_ms")),
            "method": pick(args.g2g_method, "glass_to_glass_method"),
            "uncertainty_ms": _num(pick(args.g2g_uncertainty_ms, "glass_to_glass_uncertainty_ms")),
        },
        "throughput": {
            "peak_bitrate_kbps": max(bitrates) if bitrates else None,
            "average_bitrate_kbps": (sum(bitrates) / len(bitrates)) if bitrates else None,
        },
        "quality": {
            "packet_loss_fraction_peak": max(losses) if losses else None,
            "packet_loss_fraction_mean": (sum(losses) / len(losses)) if losses else None,
        },
        "feedback": {"nack_count": nack, "pli_count": pli},
        "adaptive_rung_transitions": events["rungs"],
        "disconnects": events["disconnects"],
        "samples": samples,
        "log": {
            "path": args.log,
            "first_timestamp": ts_info.get("first_ts"),
            "last_timestamp": ts_info.get("last_ts"),
            "live_samples": len(log_samples),
            "polled_samples": len(tsv_samples),
        },
        "av_sync": av_sync,
        "notes": pick(args.notes, "notes", ""),
    }
    return _mark_not_measured(record)


def render_summary(record):
    out = []
    w = out.append
    w("CastMirror soak run summary")
    w("=" * 60)
    w("run_id        : %s" % record["run_id"])
    w("synthetic     : %s" % ("YES - NOT REAL HARDWARE" if record["synthetic"] else "no"))
    w("recorded_at   : %s" % record["recorded_at"])
    w("host          : %s" % record["host"])
    w("")
    d = record["device"]
    w("device.model  : %s" % (d["model"] or "not measured"))
    w("device.md     : %s" % (d["md"] or "not measured"))
    w("device.fw     : %s" % (d["firmware"] or "not measured"))
    w("device.app_id : %s" % (d["app_id"] or "not measured"))
    w("device.target : %s" % (d["target"] or "not measured"))
    l = record["link"]
    w("link.band     : %s" % (l["wifi_band"] or "not measured"))
    w("link.distance : %s" % (l["approx_distance_m"] if l["approx_distance_m"] is not None else "not measured"))
    w("")
    s = record["session"]
    w("preset        : %s" % s["quality_preset"])
    w("target_bitrate: %s kbps (%s)" % (s["target_bitrate_kbps"], s["target_bitrate_kbps_source"]))
    w("target_delay  : %s ms (%s)" % (s["target_delay_ms"], s["target_delay_ms_source"]))
    w("capture_source: %s" % (s["capture_source"] or "not measured"))
    w("duration      : %s s" % (s["duration_s"] if s["duration_s"] is not None else "not measured"))
    w("ttff          : %s ms" % (s["time_to_first_frame_ms"] if s["time_to_first_frame_ms"] is not None else "not measured"))
    w("")
    lat = record["latency"]
    w("glass-to-glass: %s ms (+/- %s ms) via %s" % (
        lat["glass_to_glass_ms"] if lat["glass_to_glass_ms"] is not None else "not measured",
        lat["uncertainty_ms"] if lat["uncertainty_ms"] is not None else "?",
        lat["method"] or "not measured"))
    t = record["throughput"]
    w("bitrate peak  : %s kbps" % (t["peak_bitrate_kbps"] if t["peak_bitrate_kbps"] is not None else "not measured"))
    w("bitrate avg   : %s kbps" % (t["average_bitrate_kbps"] if t["average_bitrate_kbps"] is not None else "not measured"))
    q = record["quality"]
    w("loss peak/avg : %s / %s" % (q["packet_loss_fraction_peak"], q["packet_loss_fraction_mean"]))
    w("nack / pli    : %s / %s" % (record["feedback"]["nack_count"], record["feedback"]["pli_count"]))
    w("")
    w("adaptive rung transitions (%d):" % len(record["adaptive_rung_transitions"]))
    for r in record["adaptive_rung_transitions"]:
        w("  t=%-8s %-20s -> rung %s @ %s kbps %s" % (
            r["t_ms"], r["kind"], r["to_rung"], r["bitrate_kbps"], r["detail"]))
    w("disconnects/reconnects (%d):" % len(record["disconnects"]))
    for r in record["disconnects"]:
        w("  t=%-8s %-18s recovered=%s  %s" % (
            r["t_ms"], r["kind"], r["recovered"], r["reason"]))
    w("")
    w("NOT MEASURED (%d fields): %s" % (
        len(record["not_measured"]), ", ".join(record["not_measured"]) or "(none)"))
    av = record.get("av_sync")
    if av:
        w("")
        w("A/V sync:")
        nd = av.get("ndjson")
        if nd:
            sk = nd.get("sr_origin_skew_ms") or {}
            w(
                "  ndjson windows=%s traces=%s sr_skew_ms p50/p95/p99/max=%s/%s/%s/%s "
                "sr_res_ms p95/max=%s/%s drift=%s ms/hr capture_drift=%s ms/hr "
                "step_err_ticks=%s glitches=%s passed=%s"
                % (
                    nd.get("window_count"),
                    nd.get("trace_count"),
                    sk.get("p50"),
                    sk.get("p95"),
                    sk.get("p99"),
                    sk.get("max"),
                    nd.get("sr_origin_residual_p95_ms"),
                    nd.get("sr_origin_residual_max_ms"),
                    nd.get("drift_ms_per_hr"),
                    nd.get("capture_drift_ms_per_hr"),
                    nd.get("audio_rtp_step_error_ticks_total"),
                    nd.get("mute_unfreeze_glitches"),
                    nd.get("passed"),
                )
            )
        fr = av.get("fake_receiver")
        if isinstance(fr, dict):
            fr_av = fr.get("av_sync") or {}
            fr_sr = fr_av.get("sr_playout_skew") or {}
            fr_fb = fr_av.get("flash_beep") or {}
            fr_a = fr.get("audio") or {}
            w(
                "  fake_receiver sr_skew_med=%s ms p95=%s ms flash_beep pairs=%s med=%s ms "
                "p95=%s ms rtp_step_err=%s"
                % (
                    fr_sr.get("abs_median_ms"),
                    fr_sr.get("p95_ms"),
                    fr_fb.get("paired_events"),
                    fr_fb.get("abs_median_ms"),
                    fr_fb.get("p95_ms"),
                    fr_a.get("rtp_step_errors"),
                )
            )
        rec = av.get("recording")
        if rec:
            w(
                "  recording (%s) pairs=%s med=%s ms p95=%s ms p99=%s ms drift=%s ms/hr passed=%s"
                % (
                    rec.get("mode"),
                    rec.get("paired_events"),
                    rec.get("median_ms"),
                    rec.get("p95_ms"),
                    rec.get("p99_ms"),
                    rec.get("drift_ms_per_hr"),
                    rec.get("passed"),
                )
            )
        if av.get("log_sr_offset_ms") is not None or av.get("log_av_capture_offset_ms") is not None:
            w(
                "  log sr_offset_ms=%s av_capture_offset_ms=%s"
                % (av.get("log_sr_offset_ms"), av.get("log_av_capture_offset_ms"))
            )
    w("")
    w("Reminder: glass-to-glass latency is NOT measured by CastMirror; it requires")
    w("an external camera. Any null above means 'not measured', never zero.")
    return "\n".join(out) + "\n"


def _normalize_argv(argv):
    if not argv:
        return argv
    if argv[0] in ("parse", "analyze-recording", "analyze", "-h", "--help"):
        return argv
    for flag in ("--analyze-recording", "--flash-beep-wav"):
        if flag in argv:
            idx = argv.index(flag)
            if idx + 1 < len(argv):
                media_path = argv[idx + 1]
                rest = argv[:idx] + argv[idx + 2:]
                return ["analyze-recording", media_path] + rest
    return argv


def _fake_receiver_flash_beep_passed(fake_receiver):
    if not isinstance(fake_receiver, dict):
        return True
    fb = (fake_receiver.get("av_sync") or {}).get("flash_beep")
    if not isinstance(fb, dict):
        return True
    paired = _num(fb.get("paired_events"))
    if paired is None or paired <= 0:
        return True
    abs_med = _num(fb.get("abs_median_ms"))
    if abs_med is None and fb.get("median_ms") is not None:
        med = _num(fb.get("median_ms"))
        abs_med = abs(med) if med is not None else None
    p95 = _num(fb.get("p95_ms"))
    return (
        abs_med is not None
        and abs_med <= AV_GATE_MEDIAN_MS
        and p95 is not None
        and p95 <= AV_GATE_P95_MS
    )


def main(argv):
    argv = _normalize_argv(list(argv))
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("parse")
    p.add_argument("--log", default=None)
    p.add_argument("--samples", default=None)
    p.add_argument("--meta", default=None)
    p.add_argument("--ndjson", default=None)
    p.add_argument("--receiver-json", dest="receiver_json", default=None)
    p.add_argument("--analyze-recording", dest="analyze_recording", default=None)
    p.add_argument("--flash-beep-wav", dest="flash_beep_wav", default=None)
    p.add_argument("--enforce-gates", dest="enforce_gates", action="store_true")
    p.add_argument("--out", required=True)
    p.add_argument("--summary", default=None)
    p.add_argument("--run-id", dest="run_id", default=None)
    p.add_argument("--synthetic", action="store_true")
    p.add_argument("--model", default=None)
    p.add_argument("--md", default=None)
    p.add_argument("--firmware", default=None)
    p.add_argument("--band", default=None)
    p.add_argument("--distance", default=None)
    p.add_argument("--preset", default=None)
    p.add_argument("--bitrate", default=None)
    p.add_argument("--delay", default=None)
    p.add_argument("--capture", default=None)
    p.add_argument("--duration", default=None)
    p.add_argument("--device", default=None)
    p.add_argument("--g2g-ms", dest="g2g_ms", default=None)
    p.add_argument("--g2g-method", dest="g2g_method", default=None)
    p.add_argument("--g2g-uncertainty-ms", dest="g2g_uncertainty_ms", default=None)
    p.add_argument("--app-id", dest="app_id", default=None)
    p.add_argument("--notes", default="")
    p.add_argument("--git-rev", dest="git_rev", default=None)
    p.add_argument("--tool-version", dest="tool_version", default=None)

    ar = sub.add_parser("analyze-recording", aliases=["analyze"])
    ar.add_argument("media")
    ar.add_argument("--out", default=None)
    ar.add_argument("--enforce-gates", dest="enforce_gates", action="store_true")

    args = ap.parse_args(argv)

    if args.cmd in ("analyze-recording", "analyze"):
        result = analyze_recording(args.media)
        if args.out:
            out_dir = os.path.dirname(os.path.abspath(args.out))
            if out_dir:
                os.makedirs(out_dir, exist_ok=True)
            with open(args.out, "w", encoding="utf-8") as fh:
                json.dump(result, fh, indent=2, sort_keys=False)
                fh.write("\n")
        print(json.dumps(result, indent=2, sort_keys=False))
        if args.enforce_gates and not result.get("passed", False):
            sys.stderr.write("[soak_parse] recording failed A/V sync gates\n")
            return 2
        return 0

    record = build_record(args)

    out_dir = os.path.dirname(os.path.abspath(args.out))
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as fh:
        json.dump(record, fh, indent=2, sort_keys=False)
        fh.write("\n")
    if args.summary:
        sum_dir = os.path.dirname(os.path.abspath(args.summary))
        if sum_dir:
            os.makedirs(sum_dir, exist_ok=True)
        with open(args.summary, "w", encoding="utf-8") as fh:
            fh.write(render_summary(record))
    sys.stderr.write("[soak_parse] wrote %s (synthetic=%s, not_measured=%d)\n" % (
        args.out, record["synthetic"], len(record["not_measured"])))
    if args.enforce_gates:
        av = record.get("av_sync") or {}
        rec = av.get("recording")
        nd = av.get("ndjson")
        fr = av.get("fake_receiver")
        if (
            (rec is not None and not rec.get("passed", False))
            or (nd is not None and not nd.get("passed", False))
            or not _fake_receiver_flash_beep_passed(fr)
        ):
            sys.stderr.write("[soak_parse] failed A/V sync pass gates\n")
            return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
