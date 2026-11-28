#!/usr/bin/env python3
"""
vision_server.py - camera + detection service for the chess board.

The game ESP32 calls   GET http://<this PC>:5000/scan?cam=<ESP IP>
This script then
  1. grabs frames from the ESP32-CAM (http://<ESP IP>/capture) until the board is clear (no hand, nothing moving),
  2. runs the SAME detection as grids_test.py (board finding, checker check, occupancy per square),
  3. answers with JSON, squares already converted to GAME coordinates:
       {"ok": true,  "occ": "<64 chars 0/1>", "unsure": "<64 chars 0/1>", "col": "<64 chars>", "checker": 0.99}
     col (colour mode only): '-' empty, 'W' painted / white-side piece, 'B' dark / black-side piece, '?' not sure.
       {"ok": false, "reason": "...", "short": "<=16 chars for the LCD>"}
     Index i = rank_index*8 + file_index  (i=0 is a1, i=7 is h1, i=8 is a2 ... i=63 is h8).

Orientation: the letters printed on the board (A-H, Python ROWS) are the chess FILES a-h and the numbers
(1-8, Python COLS) are the chess RANKS, with A1 = white rook corner. If your board turns out mirrored,
use --flip-files and/or --flip-ranks.

Run:   python vision_server.py            (grids_test.py must be in the same folder)
Needs: pip install opencv-python numpy requests
Windows: allow Python through the firewall (private network) the first time it asks.
"""
import argparse
import json
import socket
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

import cv2
import numpy as np
import requests

import grids_test as gt

scan_lock = threading.Lock()
CFG = None          # parsed command line, set in main()


def short_reason(msg):
    m = msg.lower()
    if "board not found" in m:
        return "Board not found"
    if "hand" in m:
        return "Hand in frame"
    if "moving" in m:
        return "Hold still"
    if "checker" in m or "grid" in m:
        return "Grid unclear"
    if "camera" in m or "no frame" in m:
        return "Camera error"
    return "Scan failed"


def to_game_coordinates(squares, rotate, flip_files, flip_ranks):
    view = [[squares[gt.ROWS[i] + gt.COLS[j]] for j in range(8)] for i in range(8)]
    for _ in range((rotate // 90) % 4):
        view = [list(row) for row in zip(*view)][::-1]
    occ, unsure, col = [], [], []
    for rank in range(8):
        for file in range(8):
            f = 7 - file if flip_files else file
            r = 7 - rank if flip_ranks else rank
            sq = view[7 - r][f]
            occ.append("1" if sq["occupied"] else "0")
            unsure.append("1" if sq["uncertain"] else "0")
            if not sq["occupied"]:
                col.append("-")
            else:
                col.append(sq.get("side").upper() if sq.get("side") else "?")
    return "".join(occ), "".join(unsure), "".join(col)


def print_game_board(occ, unsure, col=None):
    print("   game view (rank 8 on top):")
    for rank in range(7, -1, -1):
        row = ""
        for file in range(8):
            i = rank * 8 + file
            if unsure[i] == "1":
                row += "? "
            elif occ[i] == "1":
                row += (col[i] if col and col[i] in "WB" else "#") + " "
            else:
                row += ". "
        print(f"   {rank + 1} | {row}")
    print("       a b c d e f g h")


def do_scan(cam):
    sess = requests.Session()
    last = ["no frame"]

    def grab():
        for _ in range(2):
            try:
                r = sess.get(f"http://{cam}/capture", timeout=(3, 8))
                r.raise_for_status()
                img = cv2.imdecode(np.frombuffer(r.content, np.uint8), cv2.IMREAD_COLOR)
                if img is not None:
                    return img
            except Exception as e:                       # noqa: BLE001
                last[0] = f"camera error: {e}"
                print("  " + last[0])
                sess.close()
        return None

    def log(msg):
        last[0] = msg
        print("  " + msg)

    frame, _H, _parity = gt.capture_clear_board(grab, max_tries=CFG.tries, wait_s=0.5, log=log)
    if frame is None:
        return {"ok": False, "reason": last[0], "short": short_reason(last[0])}

    path = CFG.shots / "scan.jpg"
    cv2.imwrite(str(path), frame)
    CFG.ns._used_stems = set()                        # always write scan_annotated.jpg etc. (no scan_2, scan_3 ...)
    status = gt.process(path, CFG.out, CFG.ns)        # prints the board, saves scan_annotated/warped/squares
    if status != "OK":
        why = {"CHECK": "checker match too low (grid misaligned)", "HAND": "hand in frame",
               "FAIL": "board not found"}.get(status, "scan failed")
        return {"ok": False, "reason": why, "short": short_reason(why)}

    with open(CFG.out / "scan_squares.json") as f:
        data = json.load(f)
    occ, unsure, col = to_game_coordinates(data["squares"], CFG.rotate, CFG.flip_files, CFG.flip_ranks)
    print_game_board(occ, unsure, col)
    res = {"ok": True, "occ": occ, "unsure": unsure, "checker": data["checker_score"]}
    res["col"] = col
    return res


class Handler(BaseHTTPRequestHandler):
    def _send(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):                                  # noqa: N802
        url = urlparse(self.path)
        if url.path == "/status":
            self._send({"ok": True})
        elif url.path == "/scan":
            cam = parse_qs(url.query).get("cam", [CFG.cam])[0]
            if not cam:
                self._send({"ok": False, "reason": "no camera IP", "short": "No camera IP"})
                return
            print(f"\n[scan] camera {cam}")
            with scan_lock:
                try:
                    res = do_scan(cam)
                except Exception as e:                  # noqa: BLE001
                    print(f"  scan crashed: {e!r}")
                    res = {"ok": False, "reason": repr(e), "short": "Scan failed"}
            self._send(res)
        else:
            self._send({"ok": False, "reason": "unknown path"}, 404)

    def log_message(self, *_):                         # keep the console readable
        pass


def lan_ip():
    try:
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.connect(("8.8.8.8", 80))                      # no packet is sent; just picks the LAN interface
        ip = s.getsockname()[0]
        s.close()
        return ip
    except OSError:
        return "?.?.?.?"


def main():
    global CFG
    ap = argparse.ArgumentParser(description="Chess board vision server (camera + occupancy detection).")
    ap.add_argument("--port", type=int, default=5000)
    ap.add_argument("--cam", default=None, help="ESP32-CAM IP to use when the request does not name one")
    ap.add_argument("-o", "--out", default="out", help="folder for scan_annotated.jpg / scan_warped.jpg / scan_squares.json")
    ap.add_argument("--tries", type=int, default=4, help="photos tried before giving up (hand / motion / board hidden)")
    ap.add_argument("--mode", default="classic", choices=["classic", "color"])
    ap.add_argument("--rotate", type=int, default=0, choices=[0, 90, 180, 270])
    ap.add_argument("--flip-files", action="store_true", help="mirror a-h (if the board is read left/right reversed)")
    ap.add_argument("--flip-ranks", action="store_true", help="mirror 1-8 (if the board is read upside down)")
    CFG = ap.parse_args()

    CFG.out = Path(CFG.out)
    CFG.out.mkdir(parents=True, exist_ok=True)
    CFG.shots = CFG.out / "shots"
    CFG.shots.mkdir(exist_ok=True)
    # settings handed to grids_test.process() - identical to running `grids_test.py --live` with defaults
    CFG.ns = argparse.Namespace(corners=None, manual=False, margin=0, mode=CFG.mode, cam="esp",
                                hand_min=gt.HAND_MIN, no_hand=False, show=False, _used_stems=set())

    srv = ThreadingHTTPServer(("0.0.0.0", CFG.port), Handler)
    print(f"Vision server running.  Put this PC address in the board's setup portal:  {lan_ip()}")
    print(f"  http://{lan_ip()}:{CFG.port}/scan?cam=<ESP32 IP>      (Ctrl+C to stop)")
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
