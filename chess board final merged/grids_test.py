#!/usr/bin/env python3
"""
detect_squares.py - find the 8x8 squares of a chessboard in top-down photos and mark each one OCCUPIED or EMPTY.
(No piece-type or piece-colour recognition.)

Pipeline per photo:
  1. Find the board from its orange squares, then refine so every orange square sits on the 8x8 lattice
     (fallbacks: --corners "x,y,x,y,x,y,x,y"  or  --manual to click the 4 corners)
  2. Perspective-warp the board to a flat 800x800 square and cut it into 8x8 squares (--margin trims the edge)
  3. Check the grid against the orange/white checker pattern ("checker match"; below 97% -> CHECK warning)
  4. Decide occupied / empty for every square:
       --mode classic (default): white pieces (e.g. with black-marker tops) + black pieces
       --mode color            : pieces painted a colour the board never has (e.g. blue) + black pieces
  5. Save <name>_annotated.jpg, <name>_warped.jpg and <name>_squares.json (polygons + occupancy) per photo

Usage:
  python detect_squares.py board.jpg
  python detect_squares.py folder_of_images/ -o results
  python detect_squares.py photos/ --mode color
  python detect_squares.py board.jpg --manual
  python detect_squares.py board.jpg --corners "140,350,1570,350,1600,1780,110,1790"

Reading the output:  # = occupied   . = empty   ? = unsure (look at it yourself)
Trust a photo only when it says OK. A CHECK or FAIL photo should be retaken.

Needs: pip install opencv-python numpy
"""
import argparse
import json
import sys
from pathlib import Path

import cv2
import numpy as np

IMG_EXTS = {".jpg", ".jpeg", ".jfif", ".png", ".bmp", ".webp", ".tif", ".tiff"}
WARP = 800                      # warped board is WARP x WARP pixels
ROWS = "ABCDEFGH"               # top -> bottom (matches the letters printed on your board)
COLS = "12345678"               # left -> right


# --------------------------------------------------------------------------- corners
def order_corners(pts):
    """Return corners as top-left, top-right, bottom-right, bottom-left."""
    pts = np.asarray(pts, dtype=np.float32).reshape(4, 2)
    s = pts.sum(axis=1)
    d = np.diff(pts, axis=1).ravel()
    return np.array([pts[np.argmin(s)], pts[np.argmin(d)],
                     pts[np.argmax(s)], pts[np.argmax(d)]], dtype=np.float32)


def orange_sat_cut(hsv):
    """
    Saturation that separates orange from white/floor IN THIS PHOTO.
    Phone photos: orange S ~250 -> cut ~130.  ESP32-CAM: washed-out orange S ~80-145 -> cut ~60.
    Otsu split of the saturation of all warm-hued, reasonably bright pixels, clamped to a sane range.
    """
    H, S, V = hsv[..., 0], hsv[..., 1], hsv[..., 2]
    warm = ((H <= 25) | (H >= 172)) & (V > 80)
    s = S[warm][::7].reshape(-1, 1)          # subsample for speed
    if s.size < 100:
        return 130.0
    t, _ = cv2.threshold(s, 0, 255, cv2.THRESH_BINARY + cv2.THRESH_OTSU)
    return float(np.clip(t, 45, 130))


def orange_blobs(img):
    """Contours of the orange squares (the white squares blend into floors/tables, orange doesn't)."""
    hsv = cv2.cvtColor(img, cv2.COLOR_BGR2HSV)
    cut = orange_sat_cut(hsv)
    mask = cv2.inRange(hsv, (3, cut, 100), (25, 255, 255))
    k = cv2.getStructuringElement(cv2.MORPH_RECT, (9, 9))
    mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, k)        # kills wires/noise, splits diagonal touches
    cnts, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
    if not cnts:
        return mask, []
    areas = np.array([cv2.contourArea(c) for c in cnts])
    # One board square = the typical size of the LARGER blobs. (Flash glare and noise create hundreds of tiny
    # orange specks, so a plain percentile of all blobs would be far too small.) Skip the 3 biggest blobs
    # in case one is a foot / table edge, then take the median of the next 20.
    order = np.sort(areas)[::-1]
    lo = min(3, max(len(order) - 1, 0))
    ref = float(np.median(order[lo:lo + 20]))
    keep = [c for c, a in zip(cnts, areas) if 0.15 * ref < a < 1.6 * ref and a > 0.002 * mask.size]
    return mask, keep


def whole_squares(blobs):
    """Blobs that look like a complete, unobstructed orange square (pieces bite chunks out of the others)."""
    if not blobs:
        return []
    areas = np.array([cv2.contourArea(c) for c in blobs])
    ref = np.percentile(areas, 75)
    good = []
    for c, a in zip(blobs, areas):
        hull = cv2.contourArea(cv2.convexHull(c))
        if a >= 0.75 * ref and hull > 0 and a / hull >= 0.92:
            good.append(c)
    return good


def find_board_homography(img):
    """
    1) coarse: bounding rotated rectangle of all orange pixels (they span the full board)
    2) refine: every orange square centre must sit on a known lattice position -> fit a homography
    Returns H (original photo -> WARPxWARP board) or None.
    """
    _, blobs = orange_blobs(img)
    if len(blobs) < 12:
        return None
    pts = np.vstack(blobs).reshape(-1, 2).astype(np.float32)
    corners = order_corners(cv2.boxPoints(cv2.minAreaRect(pts)))
    dst = np.array([[0, 0], [WARP, 0], [WARP, WARP], [0, WARP]], dtype=np.float32)
    H = cv2.getPerspectiveTransform(corners, dst)

    cell = WARP / 8
    fit_blobs = whole_squares(blobs)
    if len(fit_blobs) < 8:                                   # too many covered -> use whatever we have
        fit_blobs = blobs
    for _ in range(3):                                       # a few refinement passes
        cen = []
        for c in fit_blobs:
            m = cv2.moments(c)
            if m["m00"] > 0:
                cen.append((m["m10"] / m["m00"], m["m01"] / m["m00"]))
        cen = cv2.perspectiveTransform(np.array(cen, np.float32).reshape(-1, 1, 2), H).reshape(-1, 2)
        idx = np.floor(cen / cell).astype(int)
        ok = (idx >= 0).all(axis=1) & (idx < 8).all(axis=1)
        cen, idx = cen[ok], idx[ok]
        if len(cen) < 8:
            break
        parity = np.bincount((idx.sum(axis=1)) % 2).argmax()  # which colour parity the orange squares use
        good = (idx.sum(axis=1) % 2) == parity
        cen, idx = cen[good], idx[good]
        ideal = (idx + 0.5) * cell
        Hr, _ = cv2.findHomography(cen, ideal, cv2.RANSAC, cell * 0.15)
        if Hr is None:
            break
        H = Hr @ H
    return H


def manual_corners(img):
    """Click TL, TR, BR, BL in that order. Press any key / close when done."""
    pts = []
    scale = min(1.0, 1000 / max(img.shape[:2]))
    view = cv2.resize(img, None, fx=scale, fy=scale)

    def on_click(event, x, y, *_):
        if event == cv2.EVENT_LBUTTONDOWN and len(pts) < 4:
            pts.append((x / scale, y / scale))
            cv2.circle(view, (x, y), 6, (0, 255, 0), -1)
            cv2.imshow("click 4 corners: TL, TR, BR, BL", view)

    cv2.imshow("click 4 corners: TL, TR, BR, BL", view)
    cv2.setMouseCallback("click 4 corners: TL, TR, BR, BL", on_click)
    while len(pts) < 4:
        if cv2.waitKey(50) == 27:
            break
    cv2.destroyAllWindows()
    return order_corners(pts) if len(pts) == 4 else None


# --------------------------------------------------------------------------- grid
def split_grid(margin):
    """Square corner coordinates in warped space: array [9, 9, 2] (row, col, xy)."""
    lo, hi = margin, WARP - margin
    xs = np.linspace(lo, hi, 9)
    ys = np.linspace(lo, hi, 9)
    gx, gy = np.meshgrid(xs, ys)
    return np.stack([gx, gy], axis=-1).astype(np.float32)


def checker_score(warped, grid):
    """
    Look at the four corners of every square (the piece circle sits in the middle, so
    the corners show the true square colour) and test for an alternating pattern.
    Returns (score 0..1, which parity is orange: 0 or 1).
    """
    hsv = cv2.cvtColor(warped, cv2.COLOR_BGR2HSV)
    sat = hsv[..., 1].astype(np.float32)
    cut = 0.8 * orange_sat_cut(hsv)              # phone ~100 (as before), ESP-cam ~50
    orange_like = np.zeros((8, 8), dtype=bool)
    for r in range(8):
        for c in range(8):
            x0, y0 = grid[r, c]
            x1, y1 = grid[r + 1, c + 1]
            w, h = x1 - x0, y1 - y0
            patches = []
            for fx, fy in ((0.12, 0.12), (0.88, 0.12), (0.12, 0.88), (0.88, 0.88)):
                px, py = int(x0 + fx * w), int(y0 + fy * h)
                patches.append(sat[max(py - 4, 0):py + 5, max(px - 4, 0):px + 5].mean())
            orange_like[r, c] = np.mean(patches) > cut
    parity = (np.add.outer(np.arange(8), np.arange(8)) % 2) == 0
    s0 = np.mean(orange_like == parity)
    s1 = np.mean(orange_like == ~parity)
    return (max(s0, s1), 0 if s0 >= s1 else 1)



# --------------------------------------------------------------------------- occupancy
# Learned weights for the white-square model (see white_square_features): logistic regression trained on
# 10 labelled photos (each also trained on 11 darker/brighter/tinted/blurred/compressed/shifted copies) of white
# pieces with black-marker tops. Leave-one-photo-out test on unseen photos: 2 errors in 288 white squares.
WHITE_MODEL = {"mean": [0.01081, 0.94111, 3.17888, 0.56154, 1.05183, 1.31569, 0.90636, 0.56366, 9.45578], "scale": [0.03747, 0.08564, 13.65965, 3.69256, 0.50294, 0.51368, 0.58029, 0.25201, 6.32316], "coef": [0.66856, 2.24698, 0.78698, 3.76952, -0.5802, -0.73645, -2.68579, -2.05523, 3.21301], "intercept": -2.13021}


def white_square_features(warped, orange_parity):
    """
    Per white square: nine lighting-normalised measurements of the recess disc and its surroundings.
    Everything that depends on brightness / colour is divided by the same number measured on the
    board's own white squares in the SAME photo, so dim, bright or tinted light cancels out.
    Returns {(r, c): [dark, V, S, tint, line1, line2, lap, shadow, std]}.
    """
    cs = WARP // 8
    hsv = cv2.cvtColor(warped, cv2.COLOR_BGR2HSV)
    lab = cv2.cvtColor(warped, cv2.COLOR_BGR2LAB).astype(np.float32)
    gray = cv2.cvtColor(warped, cv2.COLOR_BGR2GRAY).astype(np.float32)
    fine = cv2.GaussianBlur(gray, (0, 0), 0.8) - cv2.GaussianBlur(gray, (0, 0), 2.0)   # print-line band
    lap = np.abs(cv2.Laplacian(gray, cv2.CV_32F))
    yy, xx = np.mgrid[0:cs, 0:cs].astype(np.float32)
    rad = np.hypot(xx - cs / 2, yy - cs / 2) / cs
    ex, ey = np.minimum(xx, cs - 1 - xx) / cs, np.minimum(yy, cs - 1 - yy) / cs
    corner = (ex < 0.16) & (ey < 0.16)
    m20, m24, m28 = rad < 0.20, rad < 0.24, rad < 0.28
    bands = [(xx / cs > 0.58) & (xx / cs < 0.98) & (yy / cs > 0.15) & (yy / cs < 0.85),
             (xx / cs < 0.42) & (xx / cs > 0.02) & (yy / cs > 0.15) & (yy / cs < 0.85),
             (yy / cs > 0.58) & (yy / cs < 0.98) & (xx / cs > 0.15) & (xx / cs < 0.85),
             (yy / cs < 0.42) & (yy / cs > 0.02) & (xx / cs > 0.15) & (xx / cs < 0.85)]
    raw = {}
    for r in range(8):
        for c in range(8):
            if (r + c) % 2 == orange_parity:
                continue
            sl = (slice(r * cs, (r + 1) * cs), slice(c * cs, (c + 1) * cs))
            V = hsv[sl][..., 2].astype(np.float32)
            S = hsv[sl][..., 1].astype(np.float32)
            tint = lab[sl][..., 2] - 128
            fl = np.abs(fine[sl])
            raw[(r, c)] = dict(
                V=V, Vm=float(V[m24].mean()), S=float(S[m24].mean()), tint=float(tint[m24].mean()),
                l1=float(np.median(fl[m20]) / (V[m20].mean() + 1) * 100),
                l2=float(np.median(fl[m28]) / (V[m28].mean() + 1) * 100),
                lap=float(lap[sl][m24].mean()), std=float(gray[sl][m24].std()),
                Vco=float(np.median(V[corner])), tco=float(np.median(tint[corner])), lco=float(lap[sl][corner].mean()),
                Sco=float(np.median(S[corner])),
                shadow=float(min(np.percentile(V[b], 5) for b in bands)))
    ref_V = float(np.median([f["Vco"] for f in raw.values()]))
    ref_t = float(np.median([f["tco"] for f in raw.values()]))
    ref_l = float(np.median([f["lco"] for f in raw.values()])) + 1e-6
    ref_s = float(np.median([f["Sco"] for f in raw.values()]))
    out = {}
    for k, f in raw.items():
        dark = float((f["V"][m24] < 0.38 * ref_V).mean())
        out[k] = [dark, f["Vm"] / ref_V, f["S"] - ref_s, f["tint"] - ref_t, f["l1"], f["l2"],
                  f["lap"] / ref_l, f["shadow"] / ref_V, f["std"] / ref_V * 100]
    return out


def analyze_occupancy(warped, orange_parity, shadow=None, cam="phone"):
    """
    Decide occupied / empty for each of the 64 squares of the flattened board (no piece recognition).

    ORANGE squares: an empty recess is a flat orange disc that fills the whole circle. If the disc is
                    not (almost) completely orange, something sits on it or lies across it.
    WHITE squares : the hard case (white piece on a white square). A small model combines nine
                    measurements of the recess disc - brightness, colour tint, the fine printed line
                    texture that only an empty disc shows, shadows around it, ... - each compared to the
                    board's own white squares in the same photo. Dark (black) pieces are caught first.
    The `shadow` argument is kept only for backward compatibility; shadows are now looked for on all sides.
    Returns {"A1": {"occupied": bool, "confidence": 0..1, "score": ..., "uncertain": bool}, ...}
    """
    cs = WARP // 8
    hsv = cv2.cvtColor(warped, cv2.COLOR_BGR2HSV)
    yy, xx = np.mgrid[0:cs, 0:cs].astype(np.float32)
    rad = np.hypot(xx - cs / 2, yy - cs / 2) / cs
    m28 = rad < 0.28
    s_cut = 0.85 * orange_sat_cut(hsv)           # phone ~110 (as before), ESP-cam ~55
    feats = white_square_features(warped, orange_parity) if cam == "phone" else None
    esp = esp_white_squares(warped, orange_parity) if cam == "esp" else None

    out = {}
    for r in range(8):
        for c in range(8):
            name = ROWS[r] + COLS[c]
            if (r + c) % 2 == orange_parity and esp is not None:   # ---- orange square, ESP32-CAM
                occ, conf, sc = esp_orange_square(warped, hsv, r, c)
                out[name] = {"occupied": bool(occ), "confidence": conf, "score": sc, "uncertain": conf < 0.2}
                continue
            if (r + c) % 2 == orange_parity:                 # ---- orange square
                h = hsv[r * cs:(r + 1) * cs, c * cs:(c + 1) * cs]
                H, S, V = (h[..., i].astype(np.float32) for i in range(3))
                orange = float((((H >= 3) & (H <= 25) & (S > s_cut) & (V > 40))[m28]).mean())   # low V floor: orange in a cast shadow is still orange
                occ = orange < 0.78
                conf = min(1.0, abs(orange - 0.78) / 0.12)
                out[name] = {"occupied": bool(occ), "confidence": round(conf, 2),
                             "score": round(1 - orange, 2), "uncertain": conf < 0.35}
                continue
            if esp is not None:                              # ---- white square, ESP32-CAM
                occ, conf, sc = esp[(r, c)]
                out[name] = {"occupied": bool(occ), "confidence": conf, "score": sc, "uncertain": conf < 0.2}
                continue
            x = feats[(r, c)]                                # ---- white square, phone
            if x[0] > 0.3:                                   # mostly black: black piece
                out[name] = {"occupied": True, "confidence": 1.0, "score": 1.0, "uncertain": False}
                continue
            if WHITE_MODEL is None:
                raise RuntimeError("WHITE_MODEL is not set")
            z = (np.array(x) - np.array(WHITE_MODEL["mean"])) / np.array(WHITE_MODEL["scale"])
            p = float(1.0 / (1.0 + np.exp(-(z @ np.array(WHITE_MODEL["coef"]) + WHITE_MODEL["intercept"]))))
            out[name] = {"occupied": bool(p >= 0.5), "confidence": round(abs(p - 0.5) * 2, 2),
                         "score": round(p, 2), "uncertain": 0.25 < p < 0.75}
    return out


def esp_white_squares(warped, orange_parity):
    """
    White squares for low-detail cameras (ESP32-CAM). The ESP blurs away the printed lines, so an empty disc
    is almost perfectly flat and as bright as its own square's corners. Any piece (white or black) makes the
    centre darker and/or textured. Both numbers are relative to the SAME square's corners -> lighting cancels.
      empty   : centre/corners 0.96-1.01, texture <= 1.6
      occupied: centre/corners <= 0.81,   texture >= 3   (lamp glare can dim an empty disc ~12%)
    Returns {(r, c): (occupied, confidence, score)}
    """
    cs = WARP // 8
    g = cv2.cvtColor(warped, cv2.COLOR_BGR2GRAY).astype(np.float32)
    yy, xx = np.mgrid[0:cs, 0:cs]
    inner = np.hypot(xx - cs / 2, yy - cs / 2) / cs < 0.22
    corner = (np.minimum(xx, cs - 1 - xx) < 0.16 * cs) & (np.minimum(yy, cs - 1 - yy) < 0.16 * cs)
    out = {}
    for r in range(8):
        for c in range(8):
            if (r + c) % 2 == orange_parity:
                continue
            G = g[r * cs:(r + 1) * cs, c * cs:(c + 1) * cs]
            ref = float(np.median(G[corner])) + 1
            dim = 1.0 - G[inner].mean() / ref                 # 0 = as bright as the corners
            tex = G[inner].std() / ref * 100
            score = max(dim / 0.15, tex / 2.5)                # >1 = occupied (dim>0.15 or texture>2.5)
            score = float(score)
            out[(r, c)] = (score >= 1.0, round(min(1.0, abs(score - 1.0) / 0.5), 2), round(score, 2))
    return out


def esp_orange_square(warped, hsv, r, c):
    """
    Orange square, ESP32-CAM: compare the disc with the SAME square's corners, so lamp glare that washes out the
    whole square cancels. A piece makes the centre less orange (white piece), darker (black piece) or textured.
    """
    cs = WARP // 8
    yy, xx = np.mgrid[0:cs, 0:cs]
    inner = np.hypot(xx - cs / 2, yy - cs / 2) / cs < 0.22
    corner = (np.minimum(xx, cs - 1 - xx) < 0.16 * cs) & (np.minimum(yy, cs - 1 - yy) < 0.16 * cs)
    sl = (slice(r * cs, (r + 1) * cs), slice(c * cs, (c + 1) * cs))
    S = hsv[sl][..., 1].astype(np.float32)
    V = hsv[sl][..., 2].astype(np.float32)
    s_ref, v_ref = float(np.median(S[corner])) + 1, float(np.median(V[corner])) + 1
    pale = 1.0 - S[inner].mean() / s_ref                  # white piece: centre loses its orange
    dim = 1.0 - V[inner].mean() / v_ref                   # black piece: centre gets darker
    score = float(max(pale / 0.30, dim / 0.15))
    return score >= 1.0, round(min(1.0, abs(score - 1.0) / 0.5), 2), round(score, 2)


def analyze_occupancy_color(warped, orange_parity):
    """
    Occupancy for COLOURED / dark pieces (e.g. blue + black). No shadows or textures needed.

    Rule: an empty square's centre is always a board colour -
        orange square -> flat orange disc
        white square  -> light, almost colourless grey-white disc
    Anything else in the centre (strong blue/green/purple paint, black plastic) means a piece is there.
    The 'board colour' limits are measured from the white squares of the SAME photo, so they follow the lighting.
    """
    cs = WARP // 8
    hsv = cv2.cvtColor(warped, cv2.COLOR_BGR2HSV)
    yy, xx = np.mgrid[0:cs, 0:cs].astype(np.float32)
    rad = np.hypot(xx - cs / 2, yy - cs / 2) / cs
    inner = rad < 0.24
    corner = (np.minimum(xx, cs - 1 - xx) / cs < 0.16) & (np.minimum(yy, cs - 1 - yy) / cs < 0.16)

    cells = {}
    for r in range(8):
        for c in range(8):
            sl = (slice(r * cs, (r + 1) * cs), slice(c * cs, (c + 1) * cs))
            cells[(r, c)] = hsv[sl]

    white = [k for k in cells if (k[0] + k[1]) % 2 != orange_parity]
    ref_V = float(np.median([np.median(cells[k][..., 2][corner]) for k in white]))
    ref_S = float(np.median([np.median(cells[k][..., 1][corner]) for k in white]))
    s_cut = 0.85 * orange_sat_cut(hsv)
    s_max = max(min(55.0, 0.8 * s_cut), ref_S + 25.0)      # most saturation a plain white square can show
    v_min = 0.38 * ref_V                 # darker than this = black plastic (shadows stay above it)

    out = {}
    for (r, c), h in cells.items():
        H, S, V = (h[..., i].astype(np.float32) for i in range(3))
        plain_white = (S < s_max) & (V > v_min)
        if (r + c) % 2 == orange_parity:
            # an orange square normally has an orange disc, but a white/glary disc is still "board", not a piece
            board_like = ((H >= 3) & (H <= 25) & (S > s_cut) & (V > v_min)) | plain_white
        else:
            board_like = plain_white
        non_board = 1.0 - float(board_like[inner].mean())
        name = ROWS[r] + COLS[c]
        occupied = bool(non_board >= 0.25)
        # Which side does the piece belong to?  Of the pixels that are not board:
        #   dark (black plastic)             -> "b"
        #   coloured paint (blue/green/...)  -> "w"   (the painted pieces take the place of the white ones)
        dark = float(((~board_like) & (V <= v_min))[inner].mean())
        paint = float(((~board_like) & (V > v_min))[inner].mean())
        side = None
        if occupied and (dark + paint) > 0:
            lead, other = max(dark, paint), min(dark, paint)
            if other <= 0.6 * lead:                              # clear winner, otherwise leave it unknown
                side = "w" if paint > dark else "b"
        out[name] = {"occupied": occupied,
                     "confidence": round(min(1.0, abs(non_board - 0.25) / 0.2), 2),
                     "score": round(non_board, 2),
                     "uncertain": 0.12 < non_board < 0.45,
                     "side": side}
    return out

def add_piece_side(warped, orange_parity, occ):
    cs = WARP // 8
    g = cv2.cvtColor(warped, cv2.COLOR_BGR2GRAY).astype(np.float32)
    yy, xx = np.mgrid[0:cs, 0:cs].astype(np.float32)
    inner = np.hypot(xx - cs / 2, yy - cs / 2) / cs < 0.28
    corner = (np.minimum(xx, cs - 1 - xx) < 0.16 * cs) & (np.minimum(yy, cs - 1 - yy) < 0.16 * cs)
    ref = float(np.median([np.median(g[r * cs:(r + 1) * cs, c * cs:(c + 1) * cs][corner])
                           for r in range(8) for c in range(8) if (r + c) % 2 != orange_parity])) + 1
    for r in range(8):
        for c in range(8):
            o = occ[ROWS[r] + COLS[c]]
            if not o["occupied"]:
                o["side"] = None
                continue
            G = g[r * cs:(r + 1) * cs, c * cs:(c + 1) * cs]
            dark = float((G[inner] < 0.45 * ref).mean())
            o["dark"] = round(dark, 2)
            o["side"] = "b" if dark >= 0.43 else "w"
    return occ
def occupancy_text(occ):
    """ASCII board: # occupied, . empty, ? unsure  (colour mode: W = painted/white-side piece, B = dark/black-side piece)"""
    lines = ["    " + " ".join(COLS)]
    for r in range(8):
        row = []
        for c in range(8):
            o = occ[ROWS[r] + COLS[c]]
            if o["uncertain"]:
                row.append("?")
            elif o["occupied"]:
                row.append(o.get("side", None).upper() if o.get("side") else "#")
            else:
                row.append(".")
        lines.append(f"  {ROWS[r]} " + " ".join(row))
    return "\n".join(lines)

# --------------------------------------------------------------------------- hand check
HAND_MIN = 0.65                 # skin area (in board squares) above which the photo is rejected as "hand in frame"
HB, HP = 400, 160               # hand-check canvas: board size / padding around it (px)


def hand_check(img, H, orange_parity):
    """
    Is a hand / arm over or next to the board?  Returns (skin_area_in_squares, mask_in_photo_coords).
    - colour-corrects the photo with the board's own sunlit white squares (warm/cold light cancels out)
    - looks for skin colour ONLY on white squares and around the board (never on orange squares:
      shadowed orange looks like skin; a real hand always covers white squares or comes in from outside)
    - ignores specks smaller than a quarter square (ring edges, wires, glare)
    """
    cs = HB / 8
    S = np.array([[HB / WARP, 0, HP], [0, HB / WARP, HP], [0, 0, 1]])
    Hc = S @ H
    N = HB + 2 * HP
    c = cv2.warpPerspective(img, Hc, (N, N), flags=cv2.INTER_AREA).astype(np.float32)
    valid = cv2.warpPerspective(np.full(img.shape[:2], 255, np.uint8), Hc, (N, N)) > 0
    yy, xx = np.mgrid[0:N, 0:N]
    bx, by = (xx - HP) / cs, (yy - HP) / cs
    onb = (bx >= 0) & (bx < 8) & (by >= 0) & (by < 8)
    ci, ri = np.floor(bx).astype(int), np.floor(by).astype(int)
    fx, fy = bx - ci, by - ri
    whitesq = onb & (((ri + ci) % 2) != orange_parity)
    inner = (fx > 0.1) & (fx < 0.9) & (fy > 0.1) & (fy < 0.9)
    cornr = (np.minimum(fx, 1 - fx) < 0.2) & (np.minimum(fy, 1 - fy) < 0.2)
    px = c[whitesq & inner & cornr]
    lum = px.sum(1)
    ref = np.median(px[lum >= np.percentile(lum, 60)], axis=0)          # sunlit white squares only
    c = np.clip(c * (200.0 / np.maximum(ref, 1)), 0, 255).astype(np.uint8)
    ycc = cv2.cvtColor(c, cv2.COLOR_BGR2YCrCb).astype(int)
    hsv = cv2.cvtColor(c, cv2.COLOR_BGR2HSV).astype(int)
    Cr, Cb, Hh, Ss, V = ycc[..., 1], ycc[..., 2], hsv[..., 0], hsv[..., 1], hsv[..., 2]
    skin = (Cr >= 138) & (Cr <= 180) & (Cb >= 77) & (Cb <= 125) & (Ss >= 38) & (Ss <= 200) & (V >= 60) \
        & ((Hh <= 22) | (Hh >= 172))
    rim = (bx > -0.25) & (bx < 8.25) & (by > -0.25) & (by < 8.25) & ~onb   # orange edge squares bleed here
    look = valid & ((whitesq & inner) | (~onb & ~rim))
    k = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (5, 5))
    m = cv2.morphologyEx((skin & look).astype(np.uint8) * 255, cv2.MORPH_OPEN, k) > 0
    n, lab, _, _ = cv2.connectedComponentsWithStats(cv2.dilate(m.astype(np.uint8), k, iterations=3))
    keep = np.isin(lab, [j for j in range(1, n) if (m & (lab == j)).sum() >= 0.25 * cs * cs])
    m = (m & keep).astype(np.uint8) * 255
    area = float((m > 0).sum() / (cs * cs))
    mask_photo = cv2.warpPerspective(m, np.linalg.inv(Hc), (img.shape[1], img.shape[0]))
    return area, mask_photo


def capture_clear_board(grab, max_tries=10, wait_s=1.0, motion_px=25, log=print):
    """
    For the live bot (ESP-cam etc.): keep grabbing until the board is visible, no hand is in frame and
    nothing is moving. `grab()` must return a BGR frame (numpy array) or None.
    Returns (frame, H, orange_parity) or (None, None, None) after max_tries.
    Motion check: two frames `wait_s/2` apart must match on the board - catches a hand that is still
    moving away, whatever its colour (gloves, sleeves, very dark/very pale skin).
    """
    import time
    dst = np.array([[0, 0], [WARP, 0], [WARP, WARP], [0, WARP]], dtype=np.float32)
    for attempt in range(1, max_tries + 1):
        a = grab()
        time.sleep(wait_s / 2)
        b = grab()
        if a is None or b is None:
            log(f"[retake {attempt}] camera returned no frame"); time.sleep(wait_s); continue
        H = find_board_homography(b)
        Ha = find_board_homography(a)
        if H is None or Ha is None:
            log(f"[retake {attempt}] board not found (covered?)"); time.sleep(wait_s); continue
        wa = cv2.cvtColor(cv2.warpPerspective(a, Ha, (WARP, WARP)), cv2.COLOR_BGR2GRAY)
        wb = cv2.warpPerspective(b, H, (WARP, WARP))
        moved = (cv2.absdiff(cv2.GaussianBlur(wa, (9, 9), 0),
                             cv2.GaussianBlur(cv2.cvtColor(wb, cv2.COLOR_BGR2GRAY), (9, 9), 0)) > motion_px).mean()
        if moved > 0.01:
            log(f"[retake {attempt}] something is moving ({moved:.1%} of board)"); time.sleep(wait_s); continue
        score, parity = checker_score(wb, split_grid(0))
        if score < 0.97:
            log(f"[retake {attempt}] checker match {score:.0%}"); time.sleep(wait_s); continue
        area, _ = hand_check(b, H, parity)
        if area >= HAND_MIN:
            log(f"[retake {attempt}] hand in frame ({area:.1f} squares of skin)"); time.sleep(wait_s); continue
        return b, H, parity
    return None, None, None


# --------------------------------------------------------------------------- main work
def process(path, out_dir, args):
    img = cv2.imread(str(path))
    if img is None:
        print(f"[skip] cannot read {path}")
        return "SKIP"

    dst = np.array([[0, 0], [WARP, 0], [WARP, WARP], [0, WARP]], dtype=np.float32)
    corners = None
    if args.corners:
        corners = order_corners([float(v) for v in args.corners.split(",")])
    elif args.manual:
        corners = manual_corners(img)

    if corners is not None:
        H = cv2.getPerspectiveTransform(corners, dst)
    else:
        H = None if (args.corners or args.manual) else find_board_homography(img)

    if H is None:
        print(f"[FAIL] {path.name}: board not found. Try --manual or --corners.")
        return "FAIL"

    Hinv = np.linalg.inv(H)
    corners = cv2.perspectiveTransform(dst.reshape(-1, 1, 2), Hinv).reshape(4, 2)
    warped = cv2.warpPerspective(img, H, (WARP, WARP))

    grid = split_grid(args.margin)
    score, parity = checker_score(warped, grid)
    hand_area, hand_mask = (0.0, None) if args.no_hand else hand_check(img, H, parity)
    if hand_area >= args.hand_min:
        stem = path.stem
        vis = img.copy()
        vis[hand_mask > 0] = (0.4 * vis[hand_mask > 0] + 0.6 * np.array([255, 0, 255])).astype(np.uint8)
        cv2.polylines(vis, [corners.astype(np.int32)], True, (0, 255, 0), max(4, img.shape[1] // 300))
        cv2.imwrite(str(out_dir / f"{stem}_hand.jpg"), vis)
        print(f"[HAND] {path.name}: hand in frame ({hand_area:.1f} squares of skin) -> retake. "
              f"See {stem}_hand.jpg")
        return "HAND"

    # project every grid corner back into the original photo
    flat = grid.reshape(-1, 1, 2)
    grid_orig = cv2.perspectiveTransform(flat, Hinv).reshape(9, 9, 2)

    if args.mode == "color":
        occ = analyze_occupancy_color(warped, parity)
    else:
        occ = analyze_occupancy(warped, parity, cam=args.cam)
        add_piece_side(warped, parity, occ)


    squares = {}
    for r in range(8):
        for c in range(8):
            poly = np.array([grid_orig[r, c], grid_orig[r, c + 1],
                             grid_orig[r + 1, c + 1], grid_orig[r + 1, c]])
            name = ROWS[r] + COLS[c]
            squares[name] = {
                "polygon": poly.round(1).tolist(),
                "center": poly.mean(axis=0).round(1).tolist(),
                **occ[name],
            }

    # --- annotated original: red = occupied, green dot = empty, yellow = unsure
    vis = img.copy()
    overlay = img.copy()
    thick = max(2, img.shape[1] // 600)
    for name, sq in squares.items():
        poly = np.array(sq["polygon"], dtype=np.int32)
        col = (0, 200, 255) if sq["uncertain"] else ((0, 0, 255) if sq["occupied"] else (0, 200, 0))
        if sq["occupied"] or sq["uncertain"]:
            cv2.fillPoly(overlay, [poly], col)
    vis = cv2.addWeighted(overlay, 0.35, vis, 0.65, 0)
    cv2.polylines(vis, [corners.astype(np.int32)], True, (0, 255, 0), thick * 2)
    for name, sq in squares.items():
        poly = np.array(sq["polygon"], dtype=np.int32)
        cv2.polylines(vis, [poly], True, (255, 0, 255), thick)
        cx, cy = map(int, sq["center"])
        if not sq["occupied"] and not sq["uncertain"]:
            cv2.circle(vis, (cx, cy), img.shape[1] // 90, (0, 200, 0), -1)
        cv2.putText(vis, name, (cx - 25, cy + 8), cv2.FONT_HERSHEY_SIMPLEX,
                    img.shape[1] / 3000, (0, 0, 0), thick + 2)
        cv2.putText(vis, name, (cx - 25, cy + 8), cv2.FONT_HERSHEY_SIMPLEX,
                    img.shape[1] / 3000, (255, 255, 255), thick)

    # --- annotated warped board
    wvis = warped.copy()
    for name, sq in squares.items():
        r, c = ROWS.index(name[0]), COLS.index(name[1])
        x0, y0 = grid[r, c].astype(int)
        col = (0, 200, 255) if sq["uncertain"] else ((0, 0, 255) if sq["occupied"] else (0, 200, 0))
        cv2.rectangle(wvis, (x0 + 4, y0 + 4), (x0 + 28, y0 + 28), col, -1)
    for i in range(9):
        cv2.line(wvis, tuple(grid[i, 0].astype(int)), tuple(grid[i, 8].astype(int)), (255, 0, 255), 2)
        cv2.line(wvis, tuple(grid[0, i].astype(int)), tuple(grid[8, i].astype(int)), (255, 0, 255), 2)

    stem = path.stem
    n = 2
    while stem in args._used_stems:                       # two files with the same name -> don't overwrite
        stem = f"{path.stem}_{n}"
        n += 1
    args._used_stems.add(stem)
    cv2.imwrite(str(out_dir / f"{stem}_annotated.jpg"), vis)
    cv2.imwrite(str(out_dir / f"{stem}_warped.jpg"), wvis)
    with open(out_dir / f"{stem}_squares.json", "w") as f:
        json.dump({"image": path.name, "corners": corners.round(1).tolist(),
                   "checker_score": round(float(score), 3), "squares": squares}, f, indent=2)

    status = "OK " if score >= 0.97 else "CHECK"
    n_occ = sum(1 for o in occ.values() if o["occupied"])
    n_unsure = sum(1 for o in occ.values() if o["uncertain"])
    print(f"[{status}] {path.name}: 64 squares, checker match {score:.0%}, "
          f"{n_occ} occupied, {n_unsure} unsure, hand check {hand_area:.2f}")
    print(occupancy_text(occ))
    if score < 0.97:
        print("        -> grid may be misaligned; look at *_annotated.jpg, "
              "then try --manual or --margin, or retake the photo")
    if args.show:
        cv2.imshow("annotated", cv2.resize(vis, None, fx=0.4, fy=0.4))
        cv2.imshow("warped", wvis)
        cv2.waitKey(0)
        cv2.destroyAllWindows()
    return status.strip()


def live(args):
    """Press Enter -> fetch photo from the ESP32 -> analyse -> print verdict."""
    import time
    import requests

    sess = requests.Session()

    def grab():
        for _ in range(2):
            try:
                r = sess.get(f"http://{args.live}/capture", timeout=(3, 8))
                r.raise_for_status()
                img = cv2.imdecode(np.frombuffer(r.content, np.uint8), cv2.IMREAD_COLOR)
                if img is not None:
                    return img
            except Exception as e:
                print(f"  camera error: {e}")
                sess.close()
        return None

    shots = Path("shots")
    shots.mkdir(exist_ok=True)
    print(f"Using camera at http://{args.live}   (Ctrl+C to quit)")
    while True:
        try:
            input("\nPress Enter to take a photo and check the board... ")
        except (KeyboardInterrupt, EOFError):
            return
        frame, H, parity = capture_clear_board(grab, max_tries=10, wait_s=0.5)
        if frame is None:
            print("Could not get a clear photo. Check camera position / lighting.")
            continue
        path = shots / f"shot_{time.strftime('%H%M%S')}.jpg"
        cv2.imwrite(str(path), frame)
        process(path, Path(args.out), args)


def parse_corners(text):
    try:
        vals = [float(v) for v in text.split(",")]
    except ValueError:
        vals = []
    if len(vals) != 8:
        raise argparse.ArgumentTypeError('needs 8 numbers: "x,y,x,y,x,y,x,y" (the four board corners)')
    return text


def main():
    ap = argparse.ArgumentParser(description="Detect chessboard squares in top-down photos.")
    ap.add_argument("input", nargs="?", help="image file or folder of images")
    ap.add_argument("--live", metavar="ESP_IP", help="take photos from the ESP32 at this IP instead of reading files")
    ap.add_argument("-o", "--out", default="out", help="output folder (default: out)")
    ap.add_argument("--manual", action="store_true", help="click the 4 board corners yourself")
    ap.add_argument("--corners", type=parse_corners, help='hardcode corners "x,y,x,y,x,y,x,y" (any order)')
    ap.add_argument("--margin", type=int, default=0,
                    help="pixels to trim from each edge of the warped board (default 0)")
    ap.add_argument("--mode", default="classic", choices=["classic", "color"],
                    help="classic = white pieces (e.g. black-marker tops) + black pieces (default); "
                         "color = pieces painted a colour the board never has + black pieces")
    ap.add_argument("--cam", default="esp", choices=["esp", "phone"],
                    help="esp = ESP32-CAM / low-detail camera (default); phone = phone photos (learned white-square model)")
    ap.add_argument("--shadow", default=None, help=argparse.SUPPRESS)   # no longer needed, kept so old commands still run
    ap.add_argument("--hand-min", type=float, default=HAND_MIN,
                    help=f"skin area (board squares) that counts as a hand in frame (default {HAND_MIN})")
    ap.add_argument("--no-hand", action="store_true", help="skip the hand-in-frame check")
    ap.add_argument("--show", action="store_true", help="open preview windows")
    args = ap.parse_args()

    out_dir = Path(args.out)
    out_dir.mkdir(parents=True, exist_ok=True)
    args._used_stems = set()

    if args.live:
        live(args)
        return
    if not args.input:
        sys.exit("Give an image/folder, or use --live ESP_IP")

    src = Path(args.input)
    if not src.exists():
        sys.exit(f"Path not found: {src}")
    files = sorted(p for p in src.iterdir() if p.suffix.lower() in IMG_EXTS) if src.is_dir() else [src]
    if not files:
        sys.exit("No images found.")
    results = {}
    for p in files:
        results[p.name] = process(p, out_dir, args)
    if len(files) > 1:
        tally = {k: sum(1 for v in results.values() if v == k) for k in ("OK", "CHECK", "HAND", "FAIL", "SKIP")}
        print(f"\nSummary: {tally['OK']} OK, {tally['CHECK']} CHECK, {tally['HAND']} HAND, {tally['FAIL']} FAIL, {tally['SKIP']} unreadable "
              f"(of {len(files)} files). Only trust the OK photos; retake the others.")
        bad = [n for n, v in results.items() if v in ("CHECK", "HAND", "FAIL")]
        if bad:
            print("Retake / inspect:", ", ".join(bad))


if __name__ == "__main__":
    main()