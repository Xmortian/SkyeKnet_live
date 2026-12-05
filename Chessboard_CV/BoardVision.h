// BoardVision.h - on-device port of grids_test.py + vision_server.py (no OpenCV, no PC).
//
// Pipeline (same as the Python version, same constants):
//   grab 2 frames -> find board (orange squares + lattice fit) -> motion check -> checker check
//   -> hand-in-frame check -> occupancy per square (+ piece side) -> game coordinates.
//
// Portable C++11: runs on the ESP32-S3 (PSRAM needed) and on a PC (for testing against the Python code).
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace bv {

constexpr int WARP = 800;                 // warped board is WARP x WARP pixels

enum Mode { MODE_CLASSIC = 0, MODE_COLOR = 1 };

struct Config {
  Mode  mode      = MODE_CLASSIC;         // classic = white pieces + black pieces,  color = painted + black pieces
  int   rotate    = 0;                    // 0 / 90 / 180 / 270   (same as vision_server.py --rotate)
  bool  flipFiles = false;                // --flip-files
  bool  flipRanks = false;                // --flip-ranks
  int   tries     = 4;                    // photos tried before giving up (--tries)
  float waitS     = 0.5f;                 // pause after a failed photo before the retake
  bool  dualCore  = true;                 // process frame A on core 0 while core 1 handles frame B (needs ~7.3 MB PSRAM, else falls back)
  int   frameGapMs = 0;                   // extra pause between frame A and B (processing A already takes seconds)
  float handMin   = 0.65f;                // skin area (board squares) that counts as "hand in frame"
  int   maxW      = 1024;                 // largest frame the grab function can deliver
  int   maxH      = 768;
};

// Fill `bgr` (3 bytes per pixel, B,G,R order, maxW*maxH*3 bytes available) with a FRESH frame.
// Return false if the camera failed.  The width/height of the frame go to *w / *h.
typedef bool (*GrabFn)(uint8_t* bgr, int maxW, int maxH, int* w, int* h, void* ctx);

struct Result {
  bool  ok;
  char  occ[65];                          // '1' / '0'   index = rank*8 + file  (0 = a1, 7 = h1, 8 = a2 ... 63 = h8)
  char  unsure[65];                       // '1' / '0'
  char  col[65];                          // '-' empty, 'W' white-side / painted, 'B' dark / black-side, '?' not sure
  float checker;                          // checker match 0..1
  char  reason[64];                       // long text when !ok
  char  shortReason[17];                  // <= 16 chars for the LCD when !ok
};

// Full live scan = vision_server.py do_scan(): grab -> check -> retake (up to cfg.tries) -> analyse.
bool scan(GrabFn grab, void* ctx, const Config& cfg, Result& out);

// Time spent in each stage of the last scan(), in MICROSECONDS, summed over all attempts (retakes).
struct Timing {
  uint32_t grabA, findA, warpA;           // frame A: camera + JPEG decode, board finding, warp to gray
  uint32_t blurA, stallA;                 // dual-core only: frame A blur on core 0, time core 1 had to wait for it
  uint32_t wait;                          // deliberate pauses (between frames, after a failed attempt)
  uint32_t grabB, findB, warpB;           // frame B: camera + decode, board finding, warp to colour
  uint32_t motion, checker, hand;         // blur + frame compare, checker pattern, hand check
  uint32_t occupancy, debug;              // per-square analysis + coordinates, debug picture
  uint32_t total;                         // whole bv::scan()
  int      attempts;                      // photos tried
};
const Timing& lastTiming();

// Analyse ONE already-decoded frame (no retakes, no motion check). Used for testing against the Python code.
struct Diag {
  double H[9];                            // photo -> warped board
  double photoSatCut;                     // orange_sat_cut of the photo
  double warpSatCut;                      // orange_sat_cut of the warped board
  double handArea;                        // skin area in board squares
  int    parity;                          // which parity is orange
  float  conf[64];                        // per-square confidence, python naming order (A1, A2 ... H8)
  float  score[64];
  char   side[64];                        // 'w' 'b' or 0, python naming order
  char   occPy[64], unsurePy[64];         // python naming order (row = letter A..H, col = number 1..8)
};
enum Status { ST_OK = 0, ST_CHECK, ST_HAND, ST_FAIL };
Status analyzeFrame(const uint8_t* bgr, int w, int h, const Config& cfg, Result& out, Diag* diag);

// Last scan drawn on the flat board (800x800 BGR; red = piece, green = empty, yellow = unsure) for a debug page.
// Valid until the next scan. Returns NULL if there is none.
const uint8_t* debugImage(int* w, int* h);

}  // namespace bv