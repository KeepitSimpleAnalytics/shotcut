#!/usr/bin/env python3
"""
Shotcut Vision Agent — uses Claude's multimodal API to analyze video frames
captured from Shotcut's AI Controller WebSocket API.

Two modes:
  gaming      — find highlights using audio peaks + vision analysis
  instructional — sample frames uniformly, identify UI elements

Requirements:
  pip install websockets anthropic

Usage:
  python shotcut_vision_agent.py --mode gaming --api-key <ANTHROPIC_KEY>
  python shotcut_vision_agent.py --mode instructional --api-key <ANTHROPIC_KEY>
  python shotcut_vision_agent.py --mode gaming  # uses ANTHROPIC_API_KEY env var
"""

import argparse
import asyncio
import base64
import json
import logging
import os
import sys
from dataclasses import dataclass, field

import anthropic
import websockets

LOG = logging.getLogger("shotcut-vision")

# ---------------------------------------------------------------------------
# WebSocket client
# ---------------------------------------------------------------------------

class ShotcutClient:
    """Thin async wrapper around the Shotcut AI Controller WebSocket API."""

    def __init__(self, uri: str = "ws://127.0.0.1:8440", token: str | None = None):
        self._uri = uri
        self._token = token
        self._ws = None
        self._next_id = 1

    async def connect(self):
        self._ws = await websockets.connect(self._uri)
        if self._token:
            await self._call("auth", {"token": self._token})
        LOG.info("Connected to Shotcut at %s", self._uri)

    async def close(self):
        if self._ws:
            await self._ws.close()

    async def _call(self, method: str, params: dict | None = None) -> dict:
        msg_id = self._next_id
        self._next_id += 1
        payload = {"id": msg_id, "method": method}
        if params:
            payload["params"] = params
        await self._ws.send(json.dumps(payload))
        while True:
            raw = await self._ws.recv()
            resp = json.loads(raw)
            if resp.get("id") == msg_id:
                if "error" in resp:
                    raise RuntimeError(f"Shotcut error: {resp['error']}")
                return resp.get("result", {})

    # -- State queries --

    async def get_project(self) -> dict:
        return await self._call("project.getState")

    async def get_timeline(self) -> dict:
        return await self._call("timeline.getState")

    # -- Frame capture --

    async def capture_frame(self, position: int = -1, width: int = 640,
                            height: int = 360, quality: int = 65,
                            source: str = "timeline") -> dict:
        return await self._call("player.captureFrame", {
            "position": position, "width": width, "height": height,
            "quality": quality, "source": source,
        })

    async def capture_frames(self, positions: list[int], width: int = 640,
                             height: int = 360, quality: int = 65,
                             source: str = "timeline") -> dict:
        return await self._call("player.captureFrames", {
            "positions": positions, "width": width, "height": height,
            "quality": quality, "source": source,
        })

    # -- Audio --

    async def get_audio_levels(self, start: int = 0, end: int = -1,
                               step: int = 1) -> dict:
        return await self._call("audio.getLevels", {
            "start": start, "end": end, "step": step,
        })

    # -- Markers --

    async def add_marker(self, start: int, text: str, color: str = "#ff0000",
                         end: int | None = None) -> dict:
        params = {"start": start, "text": text, "color": color}
        if end is not None:
            params["end"] = end
        return await self._call("marker.add", params)


# ---------------------------------------------------------------------------
# Vision agent
# ---------------------------------------------------------------------------

@dataclass
class Event:
    """A cluster of audio peaks representing a single event."""
    start_frame: int
    peak_frame: int
    end_frame: int
    peak_level: float
    frames_data: list = field(default_factory=list)  # captured JPEG b64 strings


class VisionAgent:
    """Orchestrates frame capture and Claude multimodal analysis."""

    BATCH_SIZE = 15          # max images per Claude API call (under 20 limit)
    CAPTURE_W = 640
    CAPTURE_H = 360
    CAPTURE_Q = 65           # JPEG quality — ~35 KB per frame

    def __init__(self, client: ShotcutClient, api_key: str,
                 model: str = "claude-sonnet-4-20250514"):
        self.client = client
        self.claude = anthropic.Anthropic(api_key=api_key)
        self.model = model
        self._fps: float = 30.0

    # -- helpers --

    async def _init_project(self):
        proj = await self.client.get_project()
        self._fps = proj.get("profile", {}).get("fps", 30.0)
        LOG.info("Project fps=%.2f", self._fps)

    def _seconds_to_frames(self, seconds: float) -> int:
        return int(seconds * self._fps)

    def _frames_to_seconds(self, frames: int) -> float:
        return frames / self._fps if self._fps else 0

    @staticmethod
    def _frames_to_claude_content(frames: list[dict]) -> list[dict]:
        """Convert captured frame dicts to Claude multimodal content blocks."""
        content = []
        for f in frames:
            pos = f.get("position", "?")
            content.append({"type": "text", "text": f"Frame at position {pos}:"})
            content.append({
                "type": "image",
                "source": {
                    "type": "base64",
                    "media_type": "image/jpeg",
                    "data": f["data"],
                },
            })
        return content

    def _find_audio_peaks(self, levels: list[dict], threshold: float = 0.5) -> list[dict]:
        """Return frames where max(level0, level1) exceeds threshold."""
        peaks = []
        for entry in levels:
            lvl = max(entry.get("level0", 0), entry.get("level1", 0))
            if lvl >= threshold:
                peaks.append({"frame": entry["frame"], "level": lvl})
        return peaks

    @staticmethod
    def _cluster_peaks(peaks: list[dict], gap_frames: int) -> list[Event]:
        """Group peaks within gap_frames of each other into Events."""
        if not peaks:
            return []
        events: list[Event] = []
        cur_start = peaks[0]["frame"]
        cur_peak = peaks[0]["frame"]
        cur_level = peaks[0]["level"]

        for p in peaks[1:]:
            if p["frame"] - cur_peak <= gap_frames:
                if p["level"] > cur_level:
                    cur_peak = p["frame"]
                    cur_level = p["level"]
            else:
                events.append(Event(cur_start, cur_peak, cur_peak, cur_level))
                cur_start = p["frame"]
                cur_peak = p["frame"]
                cur_level = p["level"]
        events.append(Event(cur_start, cur_peak, cur_peak, cur_level))
        return events

    def _ask_claude(self, content: list[dict], system: str) -> str:
        resp = self.claude.messages.create(
            model=self.model,
            max_tokens=2048,
            system=system,
            messages=[{"role": "user", "content": content}],
        )
        return resp.content[0].text

    # ----------------------------------------------------------------
    # Gaming highlights mode
    # ----------------------------------------------------------------

    async def run_gaming_highlights(self, audio_threshold: float = 0.4,
                                    cluster_gap_sec: float = 3.0):
        """
        1. Audio scan with step=15 to find peaks
        2. Cluster peaks into events
        3. Capture frames around each event
        4. Send to Claude for highlight identification
        5. Add markers at confirmed highlights
        """
        await self._init_project()
        gap_frames = self._seconds_to_frames(cluster_gap_sec)

        # Step 1 — audio scan
        LOG.info("Scanning audio levels (step=15)…")
        audio = await self.client.get_audio_levels(step=15)
        levels = audio.get("levels", [])
        LOG.info("Got %d audio samples", len(levels))

        # Step 2 — find & cluster peaks
        peaks = self._find_audio_peaks(levels, threshold=audio_threshold)
        LOG.info("Found %d peak samples above %.2f", len(peaks), audio_threshold)
        events = self._cluster_peaks(peaks, gap_frames)
        LOG.info("Clustered into %d events", len(events))

        if not events:
            LOG.info("No audio events found. Try lowering --audio-threshold.")
            return

        # Step 3 — capture frames around each event
        one_sec = self._seconds_to_frames(1.0)
        for ev in events:
            positions = [
                max(0, ev.peak_frame - one_sec),
                ev.peak_frame,
                ev.peak_frame + one_sec,
            ]
            result = await self.client.capture_frames(
                positions, self.CAPTURE_W, self.CAPTURE_H, self.CAPTURE_Q)
            ev.frames_data = result.get("frames", [])

        # Step 4 — send batches to Claude
        system_prompt = (
            "You are analyzing frames from a gaming video to identify highlight moments. "
            "For each set of 3 frames (before, during, after an audio peak), determine if "
            "this is a notable highlight (kill, explosion, achievement, clutch moment, etc). "
            "Respond with JSON: {\"highlights\": [{\"event_index\": N, \"is_highlight\": bool, "
            "\"description\": \"...\", \"confidence\": 0.0-1.0}]}"
        )

        confirmed = []
        for batch_start in range(0, len(events), self.BATCH_SIZE // 3):
            batch_end = min(batch_start + self.BATCH_SIZE // 3, len(events))
            batch = events[batch_start:batch_end]

            content = []
            for i, ev in enumerate(batch):
                idx = batch_start + i
                content.append({
                    "type": "text",
                    "text": (f"Event {idx}: audio peak at frame {ev.peak_frame} "
                             f"({self._frames_to_seconds(ev.peak_frame):.1f}s), "
                             f"level={ev.peak_level:.2f}"),
                })
                content.extend(self._frames_to_claude_content(ev.frames_data))

            LOG.info("Sending events %d–%d to Claude…", batch_start, batch_end - 1)
            reply = self._ask_claude(content, system_prompt)

            try:
                # Extract JSON from reply (may have markdown fencing)
                json_str = reply
                if "```" in reply:
                    json_str = reply.split("```")[1]
                    if json_str.startswith("json"):
                        json_str = json_str[4:]
                data = json.loads(json_str)
                for h in data.get("highlights", []):
                    if h.get("is_highlight"):
                        confirmed.append((events[h["event_index"]], h))
            except (json.JSONDecodeError, IndexError, KeyError) as exc:
                LOG.warning("Failed to parse Claude response: %s", exc)
                LOG.debug("Raw reply: %s", reply)

        # Step 5 — add markers
        LOG.info("Adding %d highlight markers…", len(confirmed))
        for ev, info in confirmed:
            text = info.get("description", "Highlight")[:80]
            await self.client.add_marker(
                start=ev.peak_frame,
                text=f"[AI] {text}",
                color="#ff0000",
            )

        LOG.info("Done — %d highlights marked", len(confirmed))

    # ----------------------------------------------------------------
    # Instructional mode
    # ----------------------------------------------------------------

    async def run_instructional(self, sample_interval_sec: float = 3.0):
        """
        1. Uniform sample every N seconds
        2. Send batches to Claude to identify UI elements
        3. Add markers at identified positions
        """
        await self._init_project()

        timeline = await self.client.get_timeline()
        # Estimate total length from last clip end
        total_frames = 0
        for track in timeline.get("tracks", []):
            for clip in track.get("clips", []):
                clip_end = clip.get("start", 0) + clip.get("duration", 0)
                total_frames = max(total_frames, clip_end)
        if total_frames == 0:
            LOG.error("Timeline appears empty")
            return

        step = self._seconds_to_frames(sample_interval_sec)
        all_positions = list(range(0, total_frames, step))
        LOG.info("Sampling %d frames (every %.1fs, %d total frames)",
                 len(all_positions), sample_interval_sec, total_frames)

        system_prompt = (
            "You are analyzing frames from an instructional/tutorial video. "
            "Identify notable UI elements, screen changes, or key moments. "
            "For each frame, describe what's shown and whether it represents a "
            "significant moment worth marking (e.g., new screen, dialog box, "
            "important UI element highlighted, code change). "
            "Respond with JSON: {\"frames\": [{\"position\": N, \"notable\": bool, "
            "\"description\": \"...\", \"ui_regions\": [{\"label\": \"...\", "
            "\"x\": 0.0-1.0, \"y\": 0.0-1.0, \"w\": 0.0-1.0, \"h\": 0.0-1.0}]}]}"
        )

        marker_count = 0

        for batch_start in range(0, len(all_positions), self.BATCH_SIZE):
            batch_positions = all_positions[batch_start:batch_start + self.BATCH_SIZE]

            result = await self.client.capture_frames(
                batch_positions, self.CAPTURE_W, self.CAPTURE_H, self.CAPTURE_Q)
            frames = result.get("frames", [])
            if not frames:
                continue

            content = [{"type": "text", "text": f"Analyzing frames from instructional video (fps={self._fps:.1f}):"}]
            content.extend(self._frames_to_claude_content(frames))

            LOG.info("Sending frames %d–%d to Claude…",
                     batch_positions[0], batch_positions[-1])
            reply = self._ask_claude(content, system_prompt)

            try:
                json_str = reply
                if "```" in reply:
                    json_str = reply.split("```")[1]
                    if json_str.startswith("json"):
                        json_str = json_str[4:]
                data = json.loads(json_str)
                for f_info in data.get("frames", []):
                    if f_info.get("notable"):
                        desc = f_info.get("description", "Notable moment")[:80]
                        pos = f_info.get("position", 0)
                        await self.client.add_marker(
                            start=pos,
                            text=f"[AI] {desc}",
                            color="#0088ff",
                        )
                        marker_count += 1
            except (json.JSONDecodeError, IndexError, KeyError) as exc:
                LOG.warning("Failed to parse Claude response: %s", exc)
                LOG.debug("Raw reply: %s", reply)

        LOG.info("Done — %d markers added", marker_count)


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main():
    parser = argparse.ArgumentParser(
        description="Shotcut Vision Agent — AI-powered video analysis")
    parser.add_argument("--mode", choices=["gaming", "instructional"],
                        required=True, help="Analysis mode")
    parser.add_argument("--api-key", default=os.environ.get("ANTHROPIC_API_KEY"),
                        help="Anthropic API key (or set ANTHROPIC_API_KEY)")
    parser.add_argument("--model", default="claude-sonnet-4-20250514",
                        help="Claude model to use")
    parser.add_argument("--ws-uri", default="ws://127.0.0.1:8440",
                        help="Shotcut WebSocket URI")
    parser.add_argument("--ws-token", default=None,
                        help="Shotcut WebSocket auth token")
    parser.add_argument("--audio-threshold", type=float, default=0.4,
                        help="Audio peak threshold 0.0–1.0 (gaming mode)")
    parser.add_argument("--cluster-gap", type=float, default=3.0,
                        help="Seconds between peaks to cluster (gaming mode)")
    parser.add_argument("--sample-interval", type=float, default=3.0,
                        help="Seconds between frame samples (instructional mode)")
    parser.add_argument("--verbose", "-v", action="store_true")
    args = parser.parse_args()

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(name)s %(levelname)s %(message)s",
    )

    if not args.api_key:
        parser.error("Anthropic API key required (--api-key or ANTHROPIC_API_KEY env)")

    async def run():
        client = ShotcutClient(args.ws_uri, args.ws_token)
        await client.connect()
        try:
            agent = VisionAgent(client, args.api_key, model=args.model)
            if args.mode == "gaming":
                await agent.run_gaming_highlights(
                    audio_threshold=args.audio_threshold,
                    cluster_gap_sec=args.cluster_gap,
                )
            else:
                await agent.run_instructional(
                    sample_interval_sec=args.sample_interval,
                )
        finally:
            await client.close()

    asyncio.run(run())


if __name__ == "__main__":
    main()
