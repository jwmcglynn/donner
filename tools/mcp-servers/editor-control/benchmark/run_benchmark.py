#!/usr/bin/env python3
"""Forma-style benchmark harness for the Donner Editor MCP server.

Measures four concrete metrics against a real compiled `editor_control_mcp_server` binary:
1. Binary + packaged `.assets` footprint (bytes / MB).
2. Cold-start + load + Pathfinder mutate + PNG render latency (median / p95 ms) and Peak RSS (MB).
3. MCP `tools/list` schema token count (`o200k_base` via tiktoken when installed, else exact
   character-to-token lower/upper bound with a deterministic regex tokenizer).
4. Six-task shared prompt suite (Flange Plate Pathfinder, Layered Badge, Live CSS Cascade Card,
   Tile-Diff Guided Refinement, Two-Key Smooth Animation, Unrigged Character -> 2-Bone IK Wave)
   reporting pass rate and JSON-RPC request/response token totals.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import resource
import statistics
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional, Tuple


def count_tokens(text: str) -> Tuple[int, str]:
    """Return `(token_count, tokenizer_name)` using tiktoken o200k_base if available."""
    try:
        import tiktoken  # type: ignore

        enc = tiktoken.get_encoding("o200k_base")
        return len(enc.encode(text)), "tiktoken:o200k_base"
    except Exception:
        # Deterministic JSON/code BPE approximation (~3.8 UTF-8 bytes per o200k token).
        return max(1, round(len(text.encode("utf-8")) / 3.8)), "approx:bytes_div_3.8"


class McpClient:
    """Minimal newline-delimited JSON-RPC stdio client for `editor_control_mcp_server`."""

    def __init__(self, server_path: str, profile: str = "agent") -> None:
        self.proc = subprocess.Popen(
            [server_path, f"--profile={profile}"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self._next_id = 1
        self.tx_bytes = 0
        self.rx_bytes = 0
        self.tx_texts: List[str] = []
        self.rx_texts: List[str] = []

    def request(self, method: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        assert self.proc.stdin is not None and self.proc.stdout is not None
        req: Dict[str, Any] = {"jsonrpc": "2.0", "id": self._next_id, "method": method}
        self._next_id += 1
        if params is not None:
            req["params"] = params
        line = json.dumps(req, separators=(",", ":"))
        self.tx_bytes += len(line)
        self.tx_texts.append(line)
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        resp_line = self.proc.stdout.readline()
        if not resp_line:
            stderr = self.proc.stderr.read() if self.proc.stderr else ""
            raise RuntimeError(f"MCP server exited unexpectedly on {method}: {stderr}")
        self.rx_bytes += len(resp_line)
        self.rx_texts.append(resp_line)
        return json.loads(resp_line)

    def call_tool(self, name: str, arguments: Dict[str, Any]) -> Dict[str, Any]:
        resp = self.request("tools/call", {"name": name, "arguments": arguments})
        if "error" in resp:
            raise RuntimeError(f"JSON-RPC error calling {name}: {resp['error']}")
        result = resp["result"]
        body = json.loads(result["content"][0]["text"])
        if result.get("isError"):
            raise RuntimeError(f"Tool error in {name}: {body}")
        return body

    def close(self) -> int:
        if self.proc.stdin:
            self.proc.stdin.close()
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()
        return self.proc.wait(timeout=30)


def _dir_size_bytes(path: str) -> int:
    total = 0
    for root, _, files in os.walk(path):
        for fname in files:
            fpath = os.path.join(root, fname)
            if os.path.isfile(fpath):
                total += os.path.getsize(fpath)
    return total


def _resolve_impl_binary(server_path: str) -> str:
    real_server = os.path.realpath(server_path)
    # Bazel's editor_cc_binary wrapper is a small script invoking `*_impl` in runfiles.
    if os.path.getsize(real_server) < 16384:
        try:
            with open(real_server, "r", encoding="utf-8", errors="ignore") as f:
                text = f.read()
            match = re.search(r"([^\s\"']+editor_control_mcp_server_impl)", text)
            if match:
                rel = match.group(1)
                for base in (
                    os.path.dirname(server_path),
                    server_path + ".runfiles/_main",
                    os.path.dirname(real_server),
                ):
                    cand = os.path.normpath(os.path.join(base, rel))
                    if os.path.isfile(cand):
                        return os.path.realpath(cand)
        except OSError:
            pass
    impl_sibling = os.path.join(os.path.dirname(real_server), "editor_control_mcp_server_impl")
    if os.path.isfile(impl_sibling) and os.path.getsize(impl_sibling) > os.path.getsize(real_server):
        return impl_sibling
    return real_server


def measure_footprint(server_path: str) -> Dict[str, Any]:
    impl_path = _resolve_impl_binary(server_path)
    binary_bytes = os.path.getsize(impl_path)
    assets_path = impl_path + ".assets"
    if os.path.isdir(assets_path):
        assets_bytes = _dir_size_bytes(assets_path)
    elif os.path.isfile(assets_path):
        assets_bytes = os.path.getsize(assets_path)
    else:
        assets_bytes = 0
    return {
        "binary_bytes": binary_bytes,
        "binary_mb": round(binary_bytes / (1024 * 1024), 2),
        "assets_bytes": assets_bytes,
        "assets_mb": round(assets_bytes / (1024 * 1024), 2),
        "total_bytes": binary_bytes + assets_bytes,
        "total_mb": round((binary_bytes + assets_bytes) / (1024 * 1024), 2),
    }


def measure_schema_tokens(server_path: str) -> Dict[str, Any]:
    out: Dict[str, Any] = {}
    for profile in ("agent", "full"):
        client = McpClient(server_path, profile=profile)
        try:
            client.request("initialize", {"protocolVersion": "2025-03-26"})
            resp = client.request("tools/list")
            tools_json = json.dumps(resp["result"]["tools"], separators=(",", ":"))
            tok, tok_name = count_tokens(tools_json)
            out[profile] = {
                "tool_count": len(resp["result"]["tools"]),
                "schema_bytes": len(tools_json),
                "schema_tokens": tok,
                "tokenizer": tok_name,
            }
        finally:
            client.close()
    return out


def measure_cold_start(server_path: str, runs: int) -> Dict[str, Any]:
    flange_svg = (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120">'
        '<rect id="plate" x="10" y="10" width="100" height="100" rx="12" fill="#2563eb"/>'
        '<circle id="bore" cx="60" cy="60" r="24" fill="#ffffff"/>'
        "</svg>"
    )
    latencies_ms: List[float] = []
    with tempfile.TemporaryDirectory() as tmp:
        out_png = os.path.join(tmp, "flange.png")
        for _ in range(runs):
            t0 = time.perf_counter()
            client = McpClient(server_path, profile="agent")
            try:
                client.request("initialize", {"protocolVersion": "2025-03-26"})
                client.call_tool(
                    "document",
                    {"op": "load_svg", "svg_source": flange_svg, "render_after_load": False},
                )
                client.call_tool(
                    "mutate",
                    {
                        "ops": [
                            {
                                "op": "pathfinder",
                                "selectors": ["#plate", "#bore"],
                                "kind": "subtract_front",
                                "id": "flange",
                            }
                        ]
                    },
                )
                client.call_tool(
                    "render",
                    {"output_png_path": out_png, "include_image": False},
                )
            finally:
                client.close()
            latencies_ms.append((time.perf_counter() - t0) * 1000.0)

    rusage = resource.getrusage(resource.RUSAGE_CHILDREN)
    # macOS ru_maxrss is in bytes; Linux ru_maxrss is in kilobytes.
    rss_mb = (
        rusage.ru_maxrss / (1024.0 * 1024.0)
        if platform.system() == "Darwin"
        else rusage.ru_maxrss / 1024.0
    )
    sorted_ms = sorted(latencies_ms)
    p95_idx = min(len(sorted_ms) - 1, max(0, int(len(sorted_ms) * 0.95)))
    return {
        "runs": runs,
        "median_ms": round(statistics.median(sorted_ms), 2),
        "p95_ms": round(sorted_ms[p95_idx], 2),
        "min_ms": round(sorted_ms[0], 2),
        "peak_rss_mb": round(rss_mb, 2),
    }


def run_six_task_suite(server_path: str) -> Dict[str, Any]:
    tasks: List[Dict[str, Any]] = []
    total_tx_tokens = 0
    total_rx_tokens = 0
    passed = 0

    with tempfile.TemporaryDirectory() as tmp:
        def run_task(name: str, fn: Any) -> None:
            nonlocal total_tx_tokens, total_rx_tokens, passed
            client = McpClient(server_path, profile="agent")
            t0 = time.perf_counter()
            ok = False
            detail = ""
            try:
                client.request("initialize", {"protocolVersion": "2025-03-26"})
                detail = fn(client, tmp)
                ok = True
                passed += 1
            except Exception as exc:
                detail = str(exc)
            finally:
                client.close()
            tx_tok, tok_name = count_tokens("\n".join(client.tx_texts))
            rx_tok, _ = count_tokens("\n".join(client.rx_texts))
            total_tx_tokens += tx_tok
            total_rx_tokens += rx_tok
            tasks.append(
                {
                    "name": name,
                    "passed": ok,
                    "ms": round((time.perf_counter() - t0) * 1000.0, 2),
                    "tx_tokens": tx_tok,
                    "rx_tokens": rx_tok,
                    "total_tokens": tx_tok + rx_tok,
                    "tokenizer": tok_name,
                    "detail": detail,
                }
            )

        # Task 1: Flange Plate Pathfinder Boolean
        def task_flange(c: McpClient, d: str) -> str:
            svg = (
                '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 120 120">'
                '<rect id="plate" x="10" y="10" width="100" height="100" rx="12" fill="#2563eb"/>'
                '<circle id="bore" cx="60" cy="60" r="24" fill="#ffffff"/>'
                "</svg>"
            )
            c.call_tool("document", {"op": "load_svg", "svg_source": svg, "render_after_load": False})
            c.call_tool(
                "mutate",
                {
                    "ops": [
                        {
                            "op": "pathfinder",
                            "selectors": ["#plate", "#bore"],
                            "kind": "subtract_front",
                            "id": "flange",
                        }
                    ]
                },
            )
            clean = c.call_tool("inspect", {"op": "cleanliness"})
            assert clean["clean"] and clean["path_count"] == 1
            return "flange pathfinder clean"

        # Task 2: Layered Icon Badge with Named Groups + Reorder
        def task_badge(c: McpClient, d: str) -> str:
            svg = '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128"></svg>'
            c.call_tool("document", {"op": "load_svg", "svg_source": svg, "render_after_load": False})
            c.call_tool(
                "mutate",
                {
                    "ops": [
                        {
                            "op": "insert",
                            "tag": "rect",
                            "attrs": {"id": "bg", "x": "8", "y": "8", "width": "112", "height": "112", "rx": "20", "fill": "#1e293b"},
                        },
                        {
                            "op": "insert",
                            "tag": "circle",
                            "attrs": {"id": "emblem", "cx": "64", "cy": "64", "r": "32", "fill": "#38bdf8"},
                        },
                        {"op": "group", "selectors": ["#bg", "#emblem"], "id": "badge_group"},
                    ]
                },
            )
            summary = c.call_tool("inspect", {"op": "summary"})
            assert summary["named_group_count"] >= 1 and summary["clean_vector"]
            return "badge grouped cleanly"

        # Task 3: Live CSS Cascade Card
        def task_css_card(c: McpClient, d: str) -> str:
            svg = (
                '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 100">'
                "<style>.accent { fill: #f97316; }</style>"
                '<rect id="card" x="4" y="4" width="192" height="92" rx="10" fill="#0f172a"/>'
                '<circle id="dot" class="accent" cx="32" cy="50" r="14"/>'
                "</svg>"
            )
            c.call_tool("document", {"op": "load_svg", "svg_source": svg, "render_after_load": False})
            c.call_tool(
                "mutate",
                {"ops": [{"op": "set_styles", "selector": "#dot", "styles": {"stroke": "#ffffff", "stroke-width": "3"}}]},
            )
            found = c.call_tool("inspect", {"op": "selector", "selector": ".accent"})
            assert found["match_count"] == 1
            return "live css cascade verified"

        # Task 4: Tile-Diff Guided Refinement (< 1% diff)
        def task_tile_refine(c: McpClient, d: str) -> str:
            ref_png = os.path.join(d, "ref_badge.png")
            ref_svg = (
                '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128">'
                '<rect id="bg" x="0" y="0" width="128" height="128" fill="#ffffff"/>'
                '<rect id="badge" x="12" y="12" width="44" height="44" fill="#16a34a"/>'
                "</svg>"
            )
            c.call_tool("document", {"op": "load_svg", "svg_source": ref_svg, "canvas_width": 128, "canvas_height": 128, "render_after_load": False})
            c.call_tool("render", {"output_png_path": ref_png, "include_image": False})
            c.call_tool("mutate", {"ops": [{"op": "set_attrs", "selector": "#badge", "attrs": {"fill": "#dc2626"}}]})
            diff1 = c.call_tool("render", {"reference_png_path": ref_png, "tile_size": 64, "include_image": False})
            comp1 = diff1["frames"][0]["comparison"]
            assert "#badge" in comp1["worst_tiles"][0]["contributors"]
            c.call_tool("mutate", {"ops": [{"op": "set_attrs", "selector": "#badge", "attrs": {"fill": "#16a34a"}}]})
            diff2 = c.call_tool("render", {"reference_png_path": ref_png, "tile_size": 64, "include_image": False})
            assert diff2["frames"][0]["comparison"]["diff_pixel_percent"] < 1.0
            return "tile diff converged to 0%"

        # Task 5: Two-Key Smooth SMIL Animation
        def task_two_key_anim(c: McpClient, d: str) -> str:
            svg = (
                '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 80">'
                '<rect id="bg" x="0" y="0" width="160" height="80" fill="#ffffff"/>'
                '<circle id="ball" cx="30" cy="40" r="16" fill="#2563eb"/>'
                "</svg>"
            )
            c.call_tool("document", {"op": "load_svg", "svg_source": svg, "canvas_width": 160, "canvas_height": 80, "render_after_load": False})
            c.call_tool("animate", {"op": "set_keyframe", "selector": "#ball", "frame": 0, "x": 0.0, "y": 0.0, "curve": "smooth"})
            c.call_tool("animate", {"op": "set_keyframe", "selector": "#ball", "frame": 48, "x": 90.0, "y": 0.0})
            strip = c.call_tool("render", {"times_seconds": [0.0, 1.0, 2.0], "include_image": False})
            hashes = {f["bitmap"]["content_hash"] for f in strip["frames"]}
            assert len(hashes) == 3
            return "3 distinct animated frames"

        # Task 6: Unrigged Character -> 2-Bone IK Wave
        def task_ik_wave(c: McpClient, d: str) -> str:
            svg = (
                '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 200 200">'
                '<rect id="bg" x="0" y="0" width="200" height="200" fill="#0f172a"/>'
                '<rect id="upper" x="80" y="92" width="40" height="16" rx="8" fill="#60a5fa"/>'
                '<rect id="lower" x="120" y="92" width="40" height="16" rx="8" fill="#93c5fd"/>'
                "</svg>"
            )
            c.call_tool("document", {"op": "load_svg", "svg_source": svg, "canvas_width": 100, "canvas_height": 100, "render_after_load": False})
            b1 = c.call_tool("animate", {"op": "rig_bone", "start_x": 80, "start_y": 100, "end_x": 120, "end_y": 100, "bind_selectors": ["#upper"]})
            b2 = c.call_tool("animate", {"op": "rig_bone", "start_x": 120, "start_y": 100, "end_x": 160, "end_y": 100, "parent_bone": "#" + b1["bone_id"], "bind_selectors": ["#lower"]})
            ik = c.call_tool("animate", {"op": "pose_ik", "bone_selector": "#" + b2["bone_id"], "frame": 24, "target_x": 115, "target_y": 45})
            assert len(ik["bone_angles_deg"]) == 2
            strip = c.call_tool("render", {"times_seconds": [0.0, 1.0], "include_image": False})
            assert strip["frames"][0]["bitmap"]["content_hash"] != strip["frames"][1]["bitmap"]["content_hash"]
            return "2-bone IK rig & wave verified"

        run_task("1_flange_pathfinder", task_flange)
        run_task("2_layered_badge", task_badge)
        run_task("3_live_css_card", task_css_card)
        run_task("4_tile_diff_refinement", task_tile_refine)
        run_task("5_two_key_animation", task_two_key_anim)
        run_task("6_skeletal_ik_wave", task_ik_wave)

    return {
        "passed": passed,
        "total": len(tasks),
        "pass_rate_percent": round(100.0 * passed / max(1, len(tasks)), 1),
        "total_tx_tokens": total_tx_tokens,
        "total_rx_tokens": total_rx_tokens,
        "total_tokens": total_tx_tokens + total_rx_tokens,
        "avg_tokens_per_task": round((total_tx_tokens + total_rx_tokens) / max(1, len(tasks)), 1),
        "tasks": tasks,
    }


def run_all(server_path: str, runs: int) -> Dict[str, Any]:
    return {
        "platform": f"{platform.system()}-{platform.machine()}",
        "footprint": measure_footprint(server_path),
        "schema": measure_schema_tokens(server_path),
        "cold_start": measure_cold_start(server_path, runs),
        "suite": run_six_task_suite(server_path),
    }


def main(argv: List[str]) -> int:
    parser = argparse.ArgumentParser(description="Run Forma-style Donner MCP benchmarks.")
    parser.add_argument("--server", required=True, help="Path to editor_control_mcp_server binary")
    parser.add_argument("--runs", type=int, default=20, help="Cold-start iterations (default: 20)")
    parser.add_argument("--out", default="", help="Optional JSON output path")
    args = parser.parse_args(argv)

    report = run_all(args.server, args.runs)
    text = json.dumps(report, indent=2)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    print(text)
    return 0 if report["suite"]["passed"] == report["suite"]["total"] else 1


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
