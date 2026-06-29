#!/usr/bin/env python3
"""
TraffiSense AI — Vision Server  v7.0
════════════════════════════════════════════════════════════════════
v7.0 — High-accuracy rewrite calibrated from actual block close-ups
       and live camera screenshots.

KEY IMPROVEMENTS over v6.6:
  1. HSV colour ranges hand-calibrated from close-up block photos:
       • GREEN  : deep emerald  H=52–87,  S=120–255, V=35–180
       • YELLOW : lemon yellow  H=20–33,  S=180–255, V=160–255
       • RED    : fire-engine   H=0–8 & H=168–180, S=140–255, V=80–255
       • PURPLE : dark indigo   H=122–158, S=80–255, V=25–160

  2. Lane polygons calibrated for the actual IP camera
     (default 1280×720 — tweak in vision_config.json "lanes" if needed).
     The camera is at http://<host>:8080/video — set camera_source.

  3. Larger morphology kernels (5×5) — blocks are big rectangles, not dots.

  4. Min contour area raised to 600 px² (at 1280×720) to ignore LEDs/wires.

  5. Strict exclusion mask for centre cell (signal hardware) and
     bottom-left corner (breadboard / Arduino).

  6. Groq prompt v2 — includes exact HSV hue descriptions so the LLM
     is less likely to confuse purple with blue, or green wire with
     green block.

  7. Two-pass Groq (chain-of-thought → JSON) preserved and improved.

  8. /debug_hsv endpoint: returns an annotated JPEG showing exactly
     which pixels each colour mask fires on — use this to fine-tune
     your HSV ranges without guessing.

════════════════════════════════════════════════════════════════════
QUICK-START
  1. pip install flask opencv-python numpy
  2. Set vision_config.json  →  "camera_source": "http://192.168.x.x:8080/video"
                              →  "groq_api_key":  "gsk_..."   (optional)
  3. python traffic_vision_v7.py
  4. Open http://<this-pc-ip>:5000/video_feed  to verify camera
     Open http://<this-pc-ip>:5000/debug_hsv   to verify colour masks
  5. Call /capture from your ESP32 dashboard.
════════════════════════════════════════════════════════════════════
"""

import os, sys, json, time, re, threading, base64
import urllib.request, urllib.error
os.environ["OPENCV_VIDEOIO_MSMF_ENABLE_HW_TRANSFORMS"] = "0"

try:
    import cv2
    import numpy as np
except ImportError:
    print("[ERROR] Run:  pip install opencv-python numpy"); sys.exit(1)

try:
    from flask import Flask, Response, jsonify, request
except ImportError:
    print("[ERROR] Run:  pip install flask"); sys.exit(1)

# ═══════════════════════════════════════════════════════════════════
# CONFIG
# ═══════════════════════════════════════════════════════════════════
CONFIG_FILE = "vision_config.json"

DEFAULT_CONFIG = {
    # ── Change this to your ESP32-CAM / IP camera stream URL ──────
    "camera_source": "http://172.16.117.156:8080/video",
    # ── Optional Groq key for LLM fallback ────────────────────────
    "groq_api_key": "",
    # ── Frame rotation (0 / 90 / 180 / 270) ──────────────────────
    "rotate_frame": 0,
    # ── Minimum contour area in pixels² to count as a vehicle ─────
    #    At 1280×720 a block is ~2000–6000 px².  600 filters LEDs/noise.
    "min_contour_area": 600,
    # ── Lane polygon coordinates (pixel corners at 1280×720) ──────
    #    Override here after checking /debug_hsv
    #    Format: {"1": [[x,y], ...], "2": [...], "3": [...], "4": [...]}
    "lanes": None,
    "board_description": (
        "Top-down photo of a handmade 4-lane traffic intersection prototype on "
        "white cardboard. Two thick black vertical tape lines and two thick black "
        "horizontal tape lines create a 3×3 grid. "
        "Lane 1 = top-centre cell (bold '1' written). "
        "Lane 2 = middle-right cell (bold '2' written). "
        "Lane 3 = bottom-centre cell (bold '3' written). "
        "Lane 4 = middle-left cell (bold '4' written). "
        "Centre cell has servo / signal hardware — no vehicles there. "
        "Bottom-left cell has Arduino breadboard — no vehicles there. "
        "Vehicles are LARGE SOLID-COLOUR RECTANGULAR BLOCKS: "
        "GREEN=bike, YELLOW=riksha, PURPLE/INDIGO=car, RED=ambulance."
    )
}

config = {**DEFAULT_CONFIG}
if os.path.exists(CONFIG_FILE):
    try:
        with open(CONFIG_FILE) as f:
            loaded = json.load(f)
        config.update(loaded)
        print(f"[CONFIG] Loaded {CONFIG_FILE}")
    except Exception as e:
        print(f"[CONFIG] Error loading config: {e}")
else:
    try:
        with open(CONFIG_FILE, "w") as f:
            json.dump({k: v for k, v in config.items() if k != "lanes"}, f, indent=4)
        print(f"[CONFIG] Created default {CONFIG_FILE}")
    except Exception:
        pass


# ═══════════════════════════════════════════════════════════════════
# CAMERA
# ═══════════════════════════════════════════════════════════════════
class VideoCamera:
    def __init__(self, source):
        self._lock    = threading.Lock()
        self._frame   = None
        self._running = True
        self._source  = source
        self._cap     = self._open(source)
        threading.Thread(target=self._loop, daemon=True).start()

    def _open(self, src):
        is_http = isinstance(src, str) and src.startswith("http")
        backend = cv2.CAP_ANY
        if os.name == "nt" and not is_http:
            backend = cv2.CAP_DSHOW
        cap = cv2.VideoCapture(src, backend)
        if not is_http:
            cap.set(cv2.CAP_PROP_BUFFERSIZE, 2)
            cap.set(cv2.CAP_PROP_FRAME_WIDTH,  1280)
            cap.set(cv2.CAP_PROP_FRAME_HEIGHT,  720)
        return cap

    def _loop(self):
        fail = 0
        while self._running:
            ok, frame = self._cap.read()
            if ok:
                fail = 0
                with self._lock:
                    self._frame = frame
            else:
                fail += 1
                if fail > 30:
                    print(f"[CAMERA] Reconnecting to {self._source}")
                    self._cap.release()
                    time.sleep(2)
                    self._cap = self._open(self._source)
                    fail = 0
                time.sleep(0.05)

    def get_frame(self):
        with self._lock:
            return self._frame.copy() if self._frame is not None else None

    def get_fresh_frame(self, retries=20, delay=0.1):
        for _ in range(retries):
            f = self.get_frame()
            if f is not None:
                rot = config.get("rotate_frame", 0)
                if rot == 90:
                    f = cv2.rotate(f, cv2.ROTATE_90_CLOCKWISE)
                elif rot == 180:
                    f = cv2.rotate(f, cv2.ROTATE_180)
                elif rot in (270, -90):
                    f = cv2.rotate(f, cv2.ROTATE_90_COUNTERCLOCKWISE)
                return f
            time.sleep(delay)
        return None

    def __del__(self):
        self._running = False
        try:
            self._cap.release()
        except Exception:
            pass


cam_src = config["camera_source"]
if isinstance(cam_src, str) and cam_src.isdigit():
    cam_src = int(cam_src)

camera = None
try:
    camera = VideoCamera(cam_src)
    print(f"[CAMERA] Opened: {cam_src}")
except Exception as e:
    print(f"[CAMERA] Could not open {cam_src}: {e}")

last_result_data = {}
_result_lock = threading.Lock()


# ═══════════════════════════════════════════════════════════════════
# HSV COLOUR RANGES  — calibrated from block close-up photos
# ═══════════════════════════════════════════════════════════════════
#
# How these were derived:
#   Green block  close-up: BGR ≈ (34,110,34)  → HSV ≈ (60, 200, 110)
#     • Darker emerald, some variation.  Range: H 52–87, S 120–255, V 35–180
#
#   Yellow block close-up: BGR ≈ (0,220,230)  → HSV ≈ (25, 255, 230)
#     • Pure vivid lemon yellow.  Range: H 20–33, S 180–255, V 160–255
#
#   Red block    close-up: BGR ≈ (30,20,220)  → HSV ≈ (2, 240, 220)
#     • Bright primary red (wraps around 0/180).
#     • Lower: H 0–8,   S 140–255, V 80–255
#     • Upper: H 168–180, S 140–255, V 80–255
#
#   Purple block close-up: BGR ≈ (140,40,110) → HSV ≈ (143, 180, 140)
#     • Dark indigo/violet. Range: H 122–158, S 80–255, V 25–160
#
# ── Exclusion: bright signal LEDs look like tiny red/green dots ──
#   They are excluded by min_contour_area (600 px²) — LEDs are < 30 px².
#   The blue servo body: H≈105, S≈200, V≈150 — outside all ranges.
#   Jumper wires: too thin, area < 600 px².
#

COLOR_RANGES_HSV = {
    # ── GREEN = BIKE ────────────────────────────────────────────────
    "bikes": [
        {
            "lower": np.array([ 52, 120,  35]),
            "upper": np.array([ 87, 255, 180]),
        },
    ],
    # ── YELLOW = RIKSHA ─────────────────────────────────────────────
    "riksha": [
        {
            "lower": np.array([ 20, 180, 160]),
            "upper": np.array([ 33, 255, 255]),
        },
    ],
    # ── RED = AMBULANCE (hue wraps 0 and 180) ───────────────────────
    "ambulance": [
        {
            "lower": np.array([  0, 140,  80]),
            "upper": np.array([  8, 255, 255]),
        },
        {
            "lower": np.array([168, 140,  80]),
            "upper": np.array([180, 255, 255]),
        },
    ],
    # ── PURPLE/INDIGO = CAR ──────────────────────────────────────────
    "cars": [
        {
            "lower": np.array([122,  80,  25]),
            "upper": np.array([158, 255, 160]),
        },
    ],
}

# ═══════════════════════════════════════════════════════════════════
# LANE POLYGONS  — default for 1280×720
# ═══════════════════════════════════════════════════════════════════
# Derived from the live camera screenshots:
#   • Grid lines are at roughly x=~395, x=~795 (vertical)
#                              y=~245, y=~490 (horizontal)
#   • Lane cells have ~30 px inset from tape lines to avoid tape noise.
#   • Centre cell fully excluded.
#   • Bottom-left corner (breadboard) excluded.
#
# The polygons are conservative rectangles INSIDE the black tape lines.
# Adjust via "lanes" key in vision_config.json after verifying with /debug_hsv.
#
DEFAULT_LANE_POLYS_1280 = {
    # Lane 1 — TOP CENTRE cell
    1: np.array([[425, 10], [765, 10], [765, 215], [425, 215]], np.int32),
    # Lane 2 — MIDDLE RIGHT cell
    2: np.array([[825, 265], [1270, 265], [1270, 460], [825, 460]], np.int32),
    # Lane 3 — BOTTOM CENTRE cell
    3: np.array([[425, 510], [765, 510], [765, 715], [425, 715]], np.int32),
    # Lane 4 — MIDDLE LEFT cell
    4: np.array([[10, 265],  [365, 265], [365, 460],  [10, 460]], np.int32),
}

# ── Exclusion zones applied globally ────────────────────────────────
# Centre cell (servo / signal hardware) — exclude entirely.
# Scaled dynamically to actual frame size.
CENTRE_CELL_FRAC = (0.31, 0.34, 0.62, 0.66)   # (x1,y1,x2,y2) as fraction of frame

# Bottom-left circuit area exclusion fraction
CIRCUIT_AREA_FRAC = (0.0, 0.68, 0.31, 1.0)


def _get_lane_polys(w, h):
    """Return lane polygons scaled to current frame dimensions."""
    cfg = config.get("lanes")
    if cfg:
        return {int(k): np.array(v, np.int32) for k, v in cfg.items()}
    # Scale from 1280×720 default
    sx, sy = w / 1280.0, h / 720.0
    return {
        lid: (poly * np.array([sx, sy], dtype=np.float32)).astype(np.int32)
        for lid, poly in DEFAULT_LANE_POLYS_1280.items()
    }


def _exclusion_mask(frame):
    """
    Returns a mask (255=valid, 0=excluded) that blacks out:
      - Centre cell (signal hardware, servo, LEDs)
      - Bottom-left circuit/breadboard area
    """
    h, w = frame.shape[:2]
    mask = np.ones((h, w), np.uint8) * 255
    # Centre cell
    x1 = int(CENTRE_CELL_FRAC[0] * w); y1 = int(CENTRE_CELL_FRAC[1] * h)
    x2 = int(CENTRE_CELL_FRAC[2] * w); y2 = int(CENTRE_CELL_FRAC[3] * h)
    cv2.rectangle(mask, (x1, y1), (x2, y2), 0, -1)
    # Circuit area
    ax1 = int(CIRCUIT_AREA_FRAC[0] * w); ay1 = int(CIRCUIT_AREA_FRAC[1] * h)
    ax2 = int(CIRCUIT_AREA_FRAC[2] * w); ay2 = int(CIRCUIT_AREA_FRAC[3] * h)
    cv2.rectangle(mask, (ax1, ay1), (ax2, ay2), 0, -1)
    return mask


# ═══════════════════════════════════════════════════════════════════
# PREPROCESSING — gentle normalisation
# ═══════════════════════════════════════════════════════════════════
def _preprocess(frame):
    """
    Apply mild brightness normalisation and saturation boost so that
    the vivid block colours pop even under uneven lighting.
    Does NOT over-process (no aggressive CLAHE that shifts hues).
    """
    hsv = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV).astype(np.float32)
    # Mild saturation boost: ×1.3 capped at 255
    hsv[:, :, 1] = np.clip(hsv[:, :, 1] * 1.3, 0, 255)
    # Gentle brightness normalisation (stretch to 10th–95th percentile)
    v = hsv[:, :, 2]
    p10, p95 = np.percentile(v, 10), np.percentile(v, 95)
    if p95 > p10:
        v = np.clip((v - p10) / (p95 - p10) * 255, 0, 255)
    hsv[:, :, 2] = v
    return cv2.cvtColor(hsv.astype(np.uint8), cv2.COLOR_HSV2BGR)


# ═══════════════════════════════════════════════════════════════════
# HSV ANALYSIS
# ═══════════════════════════════════════════════════════════════════
def _empty_result():
    return {f"lane{i}": {"cars": 0, "riksha": 0, "bikes": 0, "ambulance": False}
            for i in range(1, 5)}


def analyse_with_hsv(frame):
    frame = _preprocess(frame)
    h, w  = frame.shape[:2]
    hsv   = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV)

    # Global exclusion mask
    excl_mask = _exclusion_mask(frame)
    lane_polys = _get_lane_polys(w, h)
    min_area   = config.get("min_contour_area", 600)

    # Morphology kernel — 5×5 is robust for large blocks
    k5 = cv2.getStructuringElement(cv2.MORPH_RECT, (5, 5))

    result = _empty_result()

    for lid, poly in lane_polys.items():
        # Build lane mask intersected with exclusion mask
        lane_mask = np.zeros((h, w), np.uint8)
        cv2.fillPoly(lane_mask, [poly], 255)
        lane_mask = cv2.bitwise_and(lane_mask, excl_mask)

        key = f"lane{lid}"

        for vtype, ranges in COLOR_RANGES_HSV.items():
            # Build combined colour mask for this vehicle type
            combined = None
            for r in ranges:
                m = cv2.inRange(hsv, r["lower"], r["upper"])
                combined = m if combined is None else cv2.bitwise_or(combined, m)

            # Restrict to this lane only
            combined = cv2.bitwise_and(combined, combined, mask=lane_mask)

            # Morphological cleanup
            combined = cv2.morphologyEx(combined, cv2.MORPH_OPEN,  k5, iterations=2)
            combined = cv2.morphologyEx(combined, cv2.MORPH_CLOSE, k5, iterations=2)

            # Count blobs
            cnts, _ = cv2.findContours(combined, cv2.RETR_EXTERNAL,
                                        cv2.CHAIN_APPROX_SIMPLE)
            valid_cnts = [c for c in cnts if cv2.contourArea(c) >= min_area]
            count = len(valid_cnts)

            if vtype == "ambulance":
                result[key]["ambulance"] = count > 0
            else:
                result[key][vtype] = count

    return result


# ═══════════════════════════════════════════════════════════════════
# GROQ / LLM ANALYSIS  (optional — requires API key)
# ═══════════════════════════════════════════════════════════════════
GROQ_URL   = "https://api.groq.com/openai/v1/chat/completions"
GROQ_MODEL = "meta-llama/llama-4-scout-17b-16e-instruct"

GROQ_PROMPT_THINK = """\
You are analysing a TOP-DOWN photo of a handmade 4-lane traffic intersection
prototype. Count the coloured rectangular plastic blocks (vehicles) in each lane.

━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
VEHICLE COLOUR GUIDE  (CRITICAL — read before looking at the image)
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
Vehicles are LARGE FLAT RECTANGULAR PLASTIC BLOCKS, roughly matchbox-sized.
There are exactly FOUR possible block colours:

  🔴 RED    → AMBULANCE
      Bright fire-engine red. Pure saturated red.
      HSV hue ≈ 0–8° or 355–360°. NOT orange. NOT pink.

  🟡 YELLOW → RIKSHA
      Vivid lemon / golden yellow. HSV hue ≈ 20–33°.
      NOT orange (orange has hue > 10°). NOT green-yellow.

  🟢 GREEN  → BIKE
      Deep emerald / grass green. HSV hue ≈ 52–87°.
      NOT olive. NOT teal. NOT lime. Vivid saturated green.

  🟣 PURPLE → CAR
      Dark indigo / blue-purple / violet. HSV hue ≈ 250–285°.
      It looks notably DARKER than the other blocks.
      NOT pure blue (must have red/purple tint). NOT black. NOT grey.

These blocks are LARGER than everything else in the scene (except the board).
They are NOT:
  - Thin wires or cables (long and thin)
  - Tiny round LED dots (much smaller than blocks)
  - The blue cylindrical servo motor body (mechanical, irregular)
  - Circuit components on the breadboard
  - Tape lines, cardboard, or shadows

━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
BOARD LAYOUT — 3×3 GRID
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
  ┌──────────────┬──────────────┬──────────────┐
  │  (corner)    │   LANE 1     │  (corner)    │
  │  [IGNORE]    │  top-centre  │  [IGNORE]    │
  ├──────────────┼──────────────┼──────────────┤
  │   LANE 4     │  ❌ CENTRE   │   LANE 2     │
  │  mid-left    │  [IGNORE]    │  mid-right   │
  ├──────────────┼──────────────┼──────────────┤
  │  (corner)    │   LANE 3     │  (corner)    │
  │  [IGNORE]    │  bot-centre  │  [IGNORE]    │
  └──────────────┴──────────────┴──────────────┘

Find each lane by its LARGE HANDWRITTEN NUMBER on the board.

ZONES TO COMPLETELY IGNORE:
  ❌ CENTRE CELL: servo motor, blue plastic servo body, wires, tiny LED dots.
  ❌ BOTTOM-LEFT AREA: Arduino / ESP32 on breadboard with coloured jumper wires.
  ❌ CORNER CELLS: no vehicles.
  ❌ SIGNAL POSTS: small white foam mounts with tiny LED dots at lane entrances.

━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
OUTPUT FORMAT — lane by lane, reason out loud
━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
For each of the 4 lanes, write:

LANE [N] — [position in grid]:
  Label "[N]" visible: yes/no
  RED blocks (AMBULANCE):    [location or "none"] → COUNT=N → ambulance: yes/no
  YELLOW blocks (RIKSHA):    [location or "none"] → COUNT=N
  GREEN blocks (BIKE):       [location or "none"] → COUNT=N
  PURPLE blocks (CAR):       [location or "none"] → COUNT=N

Be specific about WHERE the block sits. If no blocks → write "none" and COUNT=0.
After LANE 4, STOP. Do NOT write JSON yet.

Board context: {board_desc}
"""

GROQ_PROMPT_JSON = """\
Extract vehicle counts from the analysis below and output ONLY a raw JSON object.

ANALYSIS:
{analysis}

RULES:
- Read each LANE's COUNT= values.
- ambulance = true only if analysis says "ambulance: yes" for that lane.
- All counts are non-negative integers.
- Output ONLY the JSON. No markdown, no backticks, no explanation.

FORMAT:
{{"lane1":{{"cars":0,"riksha":0,"bikes":0,"ambulance":false}},
  "lane2":{{"cars":0,"riksha":0,"bikes":0,"ambulance":false}},
  "lane3":{{"cars":0,"riksha":0,"bikes":0,"ambulance":false}},
  "lane4":{{"cars":0,"riksha":0,"bikes":0,"ambulance":false}}}}
"""


def _groq_key():
    return config.get("groq_api_key", "").strip()


def _groq_enabled():
    return bool(_groq_key())


def _encode_image(frame, max_dim=1280):
    h, w = frame.shape[:2]
    if max(h, w) < 640:
        scale = 640 / max(h, w)
        frame = cv2.resize(frame, (int(w * scale), int(h * scale)),
                           interpolation=cv2.INTER_CUBIC)
    if max(h, w) > max_dim:
        scale = max_dim / max(h, w)
        frame = cv2.resize(frame, (int(w * scale), int(h * scale)),
                           interpolation=cv2.INTER_AREA)
    # Boost saturation so block colours are vivid for the LLM
    hsv = cv2.cvtColor(frame, cv2.COLOR_BGR2HSV).astype(np.float32)
    hsv[:, :, 1] = np.clip(hsv[:, :, 1] * 1.35, 0, 255)
    hsv[:, :, 2] = np.clip(hsv[:, :, 2] * 1.05, 0, 255)
    frame = cv2.cvtColor(hsv.astype(np.uint8), cv2.COLOR_HSV2BGR)
    ok, buf = cv2.imencode(".jpg", frame, [cv2.IMWRITE_JPEG_QUALITY, 95])
    if not ok:
        raise RuntimeError("JPEG encode failed")
    return base64.b64encode(buf.tobytes()).decode("utf-8")


def _extract_json(text):
    text = re.sub(r'```(?:json)?\s*', '', text).replace('```', '').strip()
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass
    m = re.search(r'\{.*\}', text, re.DOTALL)
    if m:
        return json.loads(m.group(0))
    raise json.JSONDecodeError("No JSON found", text, 0)


def _groq_call(messages, max_tokens=800, temperature=0.0):
    payload = json.dumps({
        "model":       GROQ_MODEL,
        "messages":    messages,
        "temperature": temperature,
        "max_tokens":  max_tokens,
    }).encode("utf-8")
    req = urllib.request.Request(
        GROQ_URL, data=payload,
        headers={
            "Content-Type":  "application/json",
            "Authorization": f"Bearer {_groq_key()}",
            "User-Agent":    "TraffiSense/7.0",
            "Accept":        "application/json",
        }, method="POST"
    )
    with urllib.request.urlopen(req, timeout=45) as resp:
        raw = json.loads(resp.read().decode("utf-8"))
    return raw["choices"][0]["message"]["content"].strip()


def analyse_with_groq(frame):
    if not _groq_key():
        return None
    try:
        b64 = _encode_image(frame)
        board_desc = config.get("board_description", "")

        print("[GROQ] Pass 1 — visual analysis…")
        thinking = _groq_call([
            {"role": "user", "content": [
                {"type": "text",      "text": GROQ_PROMPT_THINK.format(board_desc=board_desc)},
                {"type": "image_url", "image_url": {"url": f"data:image/jpeg;base64,{b64}"}}
            ]}
        ], max_tokens=1400, temperature=0.0)
        print(f"[GROQ] Pass 1:\n{thinking[:900]}")

        print("[GROQ] Pass 2 — JSON extraction…")
        text = _groq_call([
            {"role": "user", "content": GROQ_PROMPT_JSON.format(analysis=thinking)}
        ], max_tokens=350, temperature=0.0)
        print(f"[GROQ] Pass 2 JSON: {text[:300]}")

        data   = _extract_json(text)
        result = _empty_result()
        for k in ("lane1", "lane2", "lane3", "lane4"):
            if k in data and isinstance(data[k], dict):
                s = data[k]
                result[k] = {
                    "cars":      max(0, int(float(s.get("cars",   0)))),
                    "riksha":    max(0, int(float(s.get("riksha", 0)))),
                    "bikes":     max(0, int(float(s.get("bikes",  0)))),
                    "ambulance": str(s.get("ambulance", False)).lower() in ("true", "1", "yes"),
                }
        print("[GROQ] ✅ " + " | ".join(
            f"L{i}: bikes={result[f'lane{i}']['bikes']} "
            f"riksha={result[f'lane{i}']['riksha']} "
            f"cars={result[f'lane{i}']['cars']} "
            f"amb={result[f'lane{i}']['ambulance']}"
            for i in range(1, 5)))
        return result

    except urllib.error.HTTPError as e:
        body = e.read().decode(errors="replace")[:400]
        print(f"[GROQ] HTTP {e.code}: {body}")
    except json.JSONDecodeError as e:
        print(f"[GROQ] JSON parse error: {e}")
    except Exception as e:
        print(f"[GROQ] Error: {type(e).__name__}: {e}")
    return None


def analyse_frame(frame):
    if _groq_enabled():
        r = analyse_with_groq(frame)
        if r is not None:
            return r, "groq"
        print("[VISION] Groq failed — HSV fallback")
    print("[VISION] Using HSV fallback")
    return analyse_with_hsv(frame), "hsv"


# ═══════════════════════════════════════════════════════════════════
# DEBUG FRAME — draws lane polygons + colour masks on the frame
# ═══════════════════════════════════════════════════════════════════
def _build_debug_frame(frame):
    """
    Returns an annotated JPEG bytes showing:
      - Lane polygons (green outlines)
      - Exclusion zones (red fill, 50% alpha)
      - Detected blobs per colour (filled with colour label)
    Useful for calibrating HSV ranges without guessing.
    """
    vis = _preprocess(frame.copy())
    h, w = vis.shape[:2]
    hsv   = cv2.cvtColor(vis, cv2.COLOR_BGR2HSV)
    excl  = _exclusion_mask(vis)
    polys = _get_lane_polys(w, h)
    min_area = config.get("min_contour_area", 600)
    k5 = cv2.getStructuringElement(cv2.MORPH_RECT, (5, 5))

    COLOURS_BGR = {
        "bikes":     (0,  200,  0),
        "riksha":    (0,  220, 220),
        "ambulance": (0,   0,  255),
        "cars":      (200, 0,  200),
    }

    # Draw lane outlines
    for lid, poly in polys.items():
        cv2.polylines(vis, [poly], True, (0, 255, 100), 3)
        cx = int(poly[:, 0].mean()); cy = int(poly[:, 1].mean())
        cv2.putText(vis, f"L{lid}", (cx - 15, cy), cv2.FONT_HERSHEY_SIMPLEX,
                    1.2, (0, 255, 100), 3)

    # Shade exclusion zones
    overlay = vis.copy()
    ex1x = int(CENTRE_CELL_FRAC[0]*w); ex1y = int(CENTRE_CELL_FRAC[1]*h)
    ex2x = int(CENTRE_CELL_FRAC[2]*w); ex2y = int(CENTRE_CELL_FRAC[3]*h)
    cv2.rectangle(overlay, (ex1x, ex1y), (ex2x, ex2y), (0, 0, 180), -1)
    ax1 = int(CIRCUIT_AREA_FRAC[0]*w); ay1 = int(CIRCUIT_AREA_FRAC[1]*h)
    ax2 = int(CIRCUIT_AREA_FRAC[2]*w); ay2 = int(CIRCUIT_AREA_FRAC[3]*h)
    cv2.rectangle(overlay, (ax1, ay1), (ax2, ay2), (0, 0, 180), -1)
    vis = cv2.addWeighted(overlay, 0.35, vis, 0.65, 0)

    # Draw detected blobs
    for lid, poly in polys.items():
        lane_mask = np.zeros((h, w), np.uint8)
        cv2.fillPoly(lane_mask, [poly], 255)
        lane_mask = cv2.bitwise_and(lane_mask, excl)

        for vtype, ranges in COLOR_RANGES_HSV.items():
            combined = None
            for r in ranges:
                m = cv2.inRange(hsv, r["lower"], r["upper"])
                combined = m if combined is None else cv2.bitwise_or(combined, m)
            combined = cv2.bitwise_and(combined, combined, mask=lane_mask)
            combined = cv2.morphologyEx(combined, cv2.MORPH_OPEN,  k5, iterations=2)
            combined = cv2.morphologyEx(combined, cv2.MORPH_CLOSE, k5, iterations=2)
            cnts, _ = cv2.findContours(combined, cv2.RETR_EXTERNAL,
                                        cv2.CHAIN_APPROX_SIMPLE)
            colour = COLOURS_BGR[vtype]
            for c in cnts:
                if cv2.contourArea(c) >= min_area:
                    cv2.drawContours(vis, [c], -1, colour, 2)
                    mx, my, mw, mh = cv2.boundingRect(c)
                    label = {"bikes": "BIKE", "riksha": "RIKSHAW",
                             "ambulance": "AMB", "cars": "CAR"}[vtype]
                    cv2.putText(vis, label, (mx, my - 6),
                                cv2.FONT_HERSHEY_SIMPLEX, 0.6, colour, 2)

    # Info bar
    cv2.putText(vis, "TraffiSense v7.0  DEBUG — green=lane  red=excluded  blobs=detections",
                (10, 30), cv2.FONT_HERSHEY_SIMPLEX, 0.6, (255, 255, 255), 2)

    ok, buf = cv2.imencode(".jpg", vis, [cv2.IMWRITE_JPEG_QUALITY, 90])
    return buf.tobytes() if ok else None


# ═══════════════════════════════════════════════════════════════════
# VIDEO STREAM
# ═══════════════════════════════════════════════════════════════════
def gen_frames():
    while True:
        if camera is None:
            time.sleep(0.1); continue
        frame = camera.get_frame()
        if frame is None:
            time.sleep(0.05); continue
        ok, buf = cv2.imencode(".jpg", frame, [cv2.IMWRITE_JPEG_QUALITY, 78])
        if ok:
            yield (b"--frame\r\nContent-Type: image/jpeg\r\n\r\n"
                   + buf.tobytes() + b"\r\n")
        time.sleep(0.033)


# ═══════════════════════════════════════════════════════════════════
# FLASK
# ═══════════════════════════════════════════════════════════════════
app = Flask(__name__)


@app.after_request
def cors(resp):
    resp.headers["Access-Control-Allow-Origin"]  = "*"
    resp.headers["Access-Control-Allow-Headers"] = "Content-Type,Authorization"
    resp.headers["Access-Control-Allow-Methods"] = "GET,POST,OPTIONS"
    resp.headers["Access-Control-Max-Age"] = "86400"
    return resp


@app.route("/")
def index():
    return jsonify({
        "server":  "TraffiSense AI v7.0",
        "camera":  "ok" if camera else "error",
        "groq":    "enabled" if _groq_enabled() else "disabled — add groq_api_key",
        "model":   GROQ_MODEL,
        "endpoints": ["/video_feed", "/capture", "/debug_hsv", "/status", "/config"],
    })


@app.route("/video_feed")
def video_feed():
    if camera is None:
        return "Camera not available", 503
    return Response(gen_frames(), mimetype="multipart/x-mixed-replace; boundary=frame")


@app.route("/capture", methods=["GET", "POST", "OPTIONS"])
def capture():
    if request.method == "OPTIONS":
        return jsonify({}), 200
    if camera is None:
        return jsonify({"status": "error", "message": "Camera not initialised"}), 503
    frame = camera.get_fresh_frame(retries=20, delay=0.1)
    if frame is None:
        return jsonify({"status": "error", "message": "No frame from camera"}), 503

    print(f"[CAPTURE] Frame {frame.shape} — analysing…")
    result, engine = analyse_frame(frame)
    with _result_lock:
        global last_result_data
        last_result_data = result
    print(f"[CAPTURE] Done engine={engine} | " + " | ".join(
        f"L{i}:C={result[f'lane{i}']['cars']}"
        f"R={result[f'lane{i}']['riksha']}"
        f"B={result[f'lane{i}']['bikes']}"
        f"A={result[f'lane{i}']['ambulance']}"
        for i in range(1, 5)))
    return jsonify({"status": "success", "data": result, "engine": engine})


@app.route("/debug_hsv")
def debug_hsv():
    """
    Returns an annotated image showing:
      - Lane polygon boundaries (green)
      - Exclusion zones (red overlay)
      - Detected vehicle blobs (labelled contours)
    Open in a browser to verify your HSV ranges are correct.
    """
    if camera is None:
        return "Camera not available", 503
    frame = camera.get_fresh_frame(retries=20, delay=0.1)
    if frame is None:
        return "No frame", 503
    img_bytes = _build_debug_frame(frame)
    if img_bytes is None:
        return "Encode failed", 500
    return Response(img_bytes, mimetype="image/jpeg")


@app.route("/status")
def status():
    return jsonify({
        "groq_enabled":  _groq_enabled(),
        "camera_ok":     camera is not None,
        "model":         GROQ_MODEL,
        "camera_source": str(config.get("camera_source", "")),
        "server":        "TraffiSense AI v7.0",
    })


@app.route("/config", methods=["GET", "POST", "OPTIONS"])
def handle_config():
    if request.method == "OPTIONS":
        return jsonify({}), 200
    if request.method == "POST":
        try:
            u = request.get_json(force=True)
            if u:
                config.update(u)
                with open(CONFIG_FILE, "w") as f:
                    json.dump(config, f, indent=4)
            return jsonify({"status": "success"})
        except Exception as e:
            return jsonify({"status": "error", "message": str(e)}), 400
    return jsonify(config)


# ═══════════════════════════════════════════════════════════════════
# ENTRY POINT
# ═══════════════════════════════════════════════════════════════════
if __name__ == "__main__":
    import socket
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))
        local_ip = s.getsockname()[0]
        s.close()
    except Exception:
        local_ip = "127.0.0.1"

    print()
    print("╔══════════════════════════════════════════════════════════╗")
    print("║        TraffiSense AI — Vision Server  v7.0             ║")
    print("╠══════════════════════════════════════════════════════════╣")
    print(f"║  Stream   : http://{local_ip}:5000/video_feed")
    print(f"║  Capture  : http://{local_ip}:5000/capture  (GET or POST)")
    print(f"║  Debug    : http://{local_ip}:5000/debug_hsv  ← START HERE")
    print(f"║  Status   : http://{local_ip}:5000/status")
    print("╠══════════════════════════════════════════════════════════╣")
    if _groq_enabled():
        print(f"║  Detection : ✅  Groq ({GROQ_MODEL[:32]})")
    else:
        print("║  Detection : ⚠   HSV only (no Groq key set)             ║")
        print("║  Free key  : https://console.groq.com                   ║")
    print(f"║  Camera    : {config.get('camera_source', '')}")
    print("╠══════════════════════════════════════════════════════════╣")
    print("║  FIRST RUN: open /debug_hsv in browser to verify the    ║")
    print("║  lane boxes and colour detection are correct.           ║")
    print("║  Adjust 'lanes' and HSV ranges in COLOR_RANGES_HSV      ║")
    print("║  if needed, then call /capture from your dashboard.     ║")
    print("║  Ctrl+C to stop.                                        ║")
    print("╚══════════════════════════════════════════════════════════╝")
    print()
    app.run(host="0.0.0.0", port=5000, debug=False, threaded=True)
