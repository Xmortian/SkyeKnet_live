// BoardVision.cpp - C++ port of grids_test.py + vision_server.py (classic/ESP-cam path and colour mode).
// Every constant, threshold and formula is copied from the Python code; the OpenCV calls it used
// (HSV/gray/YCrCb conversion, Otsu, morphology, contours, minAreaRect, findHomography, warpPerspective,
// GaussianBlur, connected components) are re-implemented here with the same maths.
//
// Not ported (never used by the board): the "phone photo" white-square model (--cam phone), --manual / --corners
// and the annotated JPEG files (replaced by debugImage()).
#include "BoardVision.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <atomic>
#include <vector>

#ifdef ARDUINO
#include <Arduino.h>
#include "freertos/semphr.h"
#include "freertos/task.h"
#define BV_LOG(...) Serial.printf(__VA_ARGS__)
#define BV_DELAY_MS(ms) delay(ms)
#define BV_YIELD() vTaskDelay(1)
#define BV_NOW_US() ((uint32_t)micros())
#define BV_FREE_PSRAM() ((size_t)ESP.getFreePsram())
#define BV_LARGEST_PSRAM() ((size_t)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM))
static void* bvAlloc(size_t n) {
  void* p = ps_malloc(n);
  return p ? p : malloc(n);
}
#else
#include <unistd.h>
#include <chrono>
#include <thread>
static uint32_t bvNowUs() {
  return (uint32_t)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#define BV_NOW_US() bvNowUs()
#define BV_FREE_PSRAM() ((size_t)1 << 30)
#define BV_LARGEST_PSRAM() ((size_t)1 << 30)
#define BV_LOG(...) printf(__VA_ARGS__)
#define BV_DELAY_MS(ms) usleep((ms) * 1000)
#define BV_YIELD() std::this_thread::yield()
static void* bvAlloc(size_t n) { return malloc(n); }
#endif

namespace bv {
namespace {

// ===================================================================== small helpers
struct Buf {                                  // big buffer in PSRAM, freed automatically
  uint8_t* p;
  size_t n;
  explicit Buf(size_t bytes = 0) : p(nullptr), n(0) { if (bytes) alloc(bytes); }
  ~Buf() { free(p); }
  bool alloc(size_t bytes) { free(p); p = (uint8_t*)bvAlloc(bytes); n = p ? bytes : 0; return p != nullptr; }
  void release() { free(p); p = nullptr; n = 0; }
  Buf(const Buf&) = delete;
  Buf& operator=(const Buf&) = delete;
};

struct DPt { double x, y; };
struct IPt { int x, y; };
struct Mat3 { double m[9]; };

static double medianOf(std::vector<double>& v) {          // np.median
  if (v.empty()) return 0;
  std::sort(v.begin(), v.end());
  size_t n = v.size();
  return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

static inline double round2(double v) { return nearbyint(v * 100.0) / 100.0; }   // python round(v, 2)

// ===================================================================== colour conversions (bit-exact with OpenCV 8-bit)
struct Tables {
  int sdiv[256], hdiv[256];
  Tables() {
    sdiv[0] = hdiv[0] = 0;
    for (int i = 1; i < 256; i++) {
      sdiv[i] = (int)lrint((255 << 12) / (double)i);
      hdiv[i] = (int)lrint((180 << 12) / (6.0 * i));
    }
  }
};
static const Tables TAB;

static inline void bgr2hsv(int b, int g, int r, int& H, int& S, int& V) {
  const Tables& T = TAB;
  int v = b, vmin = b;
  if (g > v) v = g;
  if (r > v) v = r;
  if (g < vmin) vmin = g;
  if (r < vmin) vmin = r;
  int diff = v - vmin;
  int vr = (v == r) ? -1 : 0;
  int vg = (v == g) ? -1 : 0;
  int s = (diff * T.sdiv[v] + (1 << 11)) >> 12;
  int h = (vr & (g - b)) + (~vr & ((vg & (b - r + 2 * diff)) + ((~vg) & (r - g + 4 * diff))));
  h = (h * T.hdiv[diff] + (1 << 11)) >> 12;
  if (h < 0) h += 180;
  H = h; S = s; V = v;
}
static inline int bgr2gray(int b, int g, int r) { return (b * 1868 + g * 9617 + r * 4899 + 8192) >> 14; }

// ===================================================================== Otsu + orange_sat_cut
static int otsuFromHist(const int* hist, int total) {     // cv2.threshold(..., THRESH_OTSU)
  double scale = 1.0 / total, mu = 0;
  for (int i = 0; i < 256; i++) mu += i * (double)hist[i];
  mu *= scale;
  double mu1 = 0, q1 = 0, maxSigma = 0;
  int maxVal = 0;
  for (int i = 0; i < 256; i++) {
    double p = hist[i] * scale;
    mu1 *= q1;
    q1 += p;
    double q2 = 1.0 - q1;
    if (std::min(q1, q2) < 1.1920929e-07 || std::max(q1, q2) > 1.0 - 1.1920929e-07) continue;
    mu1 = (mu1 + i * p) / q1;
    double mu2 = (mu - q1 * mu1) / q2;
    double sigma = q1 * q2 * (mu1 - mu2) * (mu1 - mu2);
    if (sigma > maxSigma) { maxSigma = sigma; maxVal = i; }
  }
  return maxVal;
}

static double cutFromHist(const int* hist, int n) {
  if (n < 100) return 130.0;
  double t = otsuFromHist(hist, n);
  return std::min(130.0, std::max(45.0, t));
}

// Saturation that separates orange from white/floor IN THIS IMAGE (every 7th warm, bright pixel, Otsu, clamp 45..130).
// Warm (H<=25 or H>=172) and bright (V>80) pixels always have red as the largest channel, so everything else is skipped.
static double orangeSatCut(const uint8_t* bgr, int w, int h) {
  int hist[256];
  memset(hist, 0, sizeof(hist));
  long cnt = 0;
  int n = 0;
  const uint8_t* p = bgr;
  for (long i = 0, N = (long)w * h; i < N; i++, p += 3) {
    int b = p[0], g = p[1], r = p[2];
    if (r <= 80 || r < g || r < b) continue;
    int H, S, V;
    bgr2hsv(b, g, r, H, S, V);
    if ((H <= 25 || H >= 172) && V > 80) {
      if (cnt % 7 == 0) { hist[S]++; n++; }
      cnt++;
    }
  }
  return cutFromHist(hist, n);
}

// ===================================================================== tiny linear algebra
static bool invert3(const Mat3& a, Mat3& o) {
  const double* m = a.m;
  double c00 = m[4] * m[8] - m[5] * m[7], c01 = m[5] * m[6] - m[3] * m[8], c02 = m[3] * m[7] - m[4] * m[6];
  double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
  if (fabs(det) < 1e-300) return false;
  double id = 1.0 / det;
  o.m[0] = c00 * id;
  o.m[1] = (m[2] * m[7] - m[1] * m[8]) * id;
  o.m[2] = (m[1] * m[5] - m[2] * m[4]) * id;
  o.m[3] = c01 * id;
  o.m[4] = (m[0] * m[8] - m[2] * m[6]) * id;
  o.m[5] = (m[2] * m[3] - m[0] * m[5]) * id;
  o.m[6] = c02 * id;
  o.m[7] = (m[1] * m[6] - m[0] * m[7]) * id;
  o.m[8] = (m[0] * m[4] - m[1] * m[3]) * id;
  return true;
}
static Mat3 mul3(const Mat3& a, const Mat3& b) {
  Mat3 r;
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++) r.m[i * 3 + j] = a.m[i * 3] * b.m[j] + a.m[i * 3 + 1] * b.m[3 + j] + a.m[i * 3 + 2] * b.m[6 + j];
  return r;
}
static inline DPt applyH(const Mat3& H, double x, double y) {
  double w = H.m[6] * x + H.m[7] * y + H.m[8];
  w = (w != 0) ? 1.0 / w : 0;
  return {(H.m[0] * x + H.m[1] * y + H.m[2]) * w, (H.m[3] * x + H.m[4] * y + H.m[5]) * w};
}

static bool solveLinear(double* A, double* b, int n) {       // Gaussian elimination with partial pivoting; b <- solution
  for (int c = 0; c < n; c++) {
    int piv = c;
    for (int r = c + 1; r < n; r++)
      if (fabs(A[r * n + c]) > fabs(A[piv * n + c])) piv = r;
    if (fabs(A[piv * n + c]) < 1e-14) return false;
    if (piv != c) {
      for (int k = 0; k < n; k++) std::swap(A[c * n + k], A[piv * n + k]);
      std::swap(b[c], b[piv]);
    }
    for (int r = c + 1; r < n; r++) {
      double f = A[r * n + c] / A[c * n + c];
      if (f == 0) continue;
      for (int k = c; k < n; k++) A[r * n + k] -= f * A[c * n + k];
      b[r] -= f * b[c];
    }
  }
  for (int r = n - 1; r >= 0; r--) {
    double s = b[r];
    for (int k = r + 1; k < n; k++) s -= A[r * n + k] * b[k];
    b[r] = s / A[r * n + r];
  }
  return true;
}

// Least-squares homography src -> dst on Hartley-normalised points (exact for 4 points = getPerspectiveTransform).
static bool fitHomography(const DPt* s, const DPt* d, int n, Mat3& H) {
  double scx = 0, scy = 0, dcx = 0, dcy = 0;
  for (int i = 0; i < n; i++) { scx += s[i].x; scy += s[i].y; dcx += d[i].x; dcy += d[i].y; }
  scx /= n; scy /= n; dcx /= n; dcy /= n;
  double sm = 0, dm = 0;
  for (int i = 0; i < n; i++) {
    sm += hypot(s[i].x - scx, s[i].y - scy);
    dm += hypot(d[i].x - dcx, d[i].y - dcy);
  }
  sm /= n; dm /= n;
  if (sm < 1e-12 || dm < 1e-12) return false;
  double ss = sqrt(2.0) / sm, ds = sqrt(2.0) / dm;
  double AtA[64], Atb[8];
  memset(AtA, 0, sizeof(AtA));
  memset(Atb, 0, sizeof(Atb));
  for (int i = 0; i < n; i++) {
    double x = (s[i].x - scx) * ss, y = (s[i].y - scy) * ss;
    double X = (d[i].x - dcx) * ds, Y = (d[i].y - dcy) * ds;
    double r1[8] = {x, y, 1, 0, 0, 0, -x * X, -y * X};
    double r2[8] = {0, 0, 0, x, y, 1, -x * Y, -y * Y};
    for (int a = 0; a < 8; a++) {
      for (int b = 0; b < 8; b++) AtA[a * 8 + b] += r1[a] * r1[b] + r2[a] * r2[b];
      Atb[a] += r1[a] * X + r2[a] * Y;
    }
  }
  if (!solveLinear(AtA, Atb, 8)) return false;
  Mat3 Hn = {{Atb[0], Atb[1], Atb[2], Atb[3], Atb[4], Atb[5], Atb[6], Atb[7], 1.0}};
  Mat3 Ts = {{ss, 0, -ss * scx, 0, ss, -ss * scy, 0, 0, 1}};
  Mat3 Td = {{ds, 0, -ds * dcx, 0, ds, -ds * dcy, 0, 0, 1}};
  Mat3 Tdi;
  if (!invert3(Td, Tdi)) return false;
  H = mul3(Tdi, mul3(Hn, Ts));
  if (fabs(H.m[8]) < 1e-12) return false;
  for (int i = 0; i < 9; i++) H.m[i] /= H.m[8];
  return true;
}

// Levenberg-Marquardt on the reprojection error (what findHomography does after RANSAC).
static void refineHomography(const std::vector<DPt>& s, const std::vector<DPt>& d, Mat3& H) {
  double p[8];
  for (int i = 0; i < 8; i++) p[i] = H.m[i] / H.m[8];
  int n = (int)s.size();
  auto cost = [&](const double* q) {
    double c = 0;
    for (int i = 0; i < n; i++) {
      double w = q[6] * s[i].x + q[7] * s[i].y + 1.0;
      if (fabs(w) < 1e-12) return 1e300;
      double ex = d[i].x - (q[0] * s[i].x + q[1] * s[i].y + q[2]) / w;
      double ey = d[i].y - (q[3] * s[i].x + q[4] * s[i].y + q[5]) / w;
      c += ex * ex + ey * ey;
    }
    return c;
  };
  double lambda = 1e-3, cur = cost(p);
  for (int iter = 0; iter < 10; iter++) {
    double JtJ[64], Jtr[8];
    memset(JtJ, 0, sizeof(JtJ));
    memset(Jtr, 0, sizeof(Jtr));
    for (int i = 0; i < n; i++) {
      double x = s[i].x, y = s[i].y;
      double w = p[6] * x + p[7] * y + 1.0;
      double px = (p[0] * x + p[1] * y + p[2]) / w, py = (p[3] * x + p[4] * y + p[5]) / w;
      double rx = d[i].x - px, ry = d[i].y - py;
      double jx[8] = {x / w, y / w, 1 / w, 0, 0, 0, -px * x / w, -px * y / w};
      double jy[8] = {0, 0, 0, x / w, y / w, 1 / w, -py * x / w, -py * y / w};
      for (int a = 0; a < 8; a++) {
        for (int b = 0; b < 8; b++) JtJ[a * 8 + b] += jx[a] * jx[b] + jy[a] * jy[b];
        Jtr[a] += jx[a] * rx + jy[a] * ry;
      }
    }
    bool improved = false;
    for (int tries = 0; tries < 8; tries++) {
      double A[64], b[8];
      memcpy(A, JtJ, sizeof(A));
      memcpy(b, Jtr, sizeof(b));
      for (int a = 0; a < 8; a++) A[a * 8 + a] += lambda * (JtJ[a * 8 + a] + 1e-12);
      if (!solveLinear(A, b, 8)) { lambda *= 10; continue; }
      double q[8];
      for (int a = 0; a < 8; a++) q[a] = p[a] + b[a];
      double c = cost(q);
      if (c < cur) {
        double step = 0;
        for (int a = 0; a < 8; a++) step += b[a] * b[a];
        memcpy(p, q, sizeof(p));
        bool done = (cur - c) < 1e-12 * cur || step < 1e-20;
        cur = c;
        lambda = std::max(lambda * 0.1, 1e-12);
        improved = true;
        if (done) iter = 99;
        break;
      }
      lambda *= 10;
    }
    if (!improved) break;
  }
  for (int i = 0; i < 8; i++) H.m[i] = p[i];
  H.m[8] = 1.0;
}

static inline double cross3(const DPt& a, const DPt& b, const DPt& c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }

static bool goodSubset(const DPt* s, const DPt* d) {
  static const int T[4][3] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}};
  for (int t = 0; t < 4; t++) {
    double cs = cross3(s[T[t][0]], s[T[t][1]], s[T[t][2]]);
    double cd = cross3(d[T[t][0]], d[T[t][1]], d[T[t][2]]);
    if (fabs(cs) < 1.0 || fabs(cd) < 1.0) return false;
    if ((cs > 0) != (cd > 0)) return false;
  }
  return true;
}

// cv2.findHomography(src, dst, cv2.RANSAC, thr)
static bool findHomographyRansac(const std::vector<DPt>& s, const std::vector<DPt>& d, double thr, Mat3& H) {
  int n = (int)s.size();
  if (n < 4) return false;
  if (n == 4) return fitHomography(s.data(), d.data(), 4, H);
  uint64_t rng = 0xffffffffffffffffULL;
  auto rnd = [&]() { rng = rng * 6364136223846793005ULL + 1442695040888963407ULL; return (uint32_t)(rng >> 33); };
  std::vector<uint8_t> best(n, 0), cur(n, 0);
  int bestCnt = 0, niters = 2000;
  for (int it = 0; it < niters; it++) {
    int idx[4];
    bool ok = false;
    for (int guard = 0; guard < 100 && !ok; guard++) {
      for (int k = 0; k < 4; k++) {
        bool dup;
        do { idx[k] = rnd() % n; dup = false; for (int j = 0; j < k; j++) if (idx[j] == idx[k]) dup = true; } while (dup);
      }
      DPt ss[4] = {s[idx[0]], s[idx[1]], s[idx[2]], s[idx[3]]}, dd[4] = {d[idx[0]], d[idx[1]], d[idx[2]], d[idx[3]]};
      ok = goodSubset(ss, dd);
    }
    if (!ok) continue;
    DPt ss[4] = {s[idx[0]], s[idx[1]], s[idx[2]], s[idx[3]]}, dd[4] = {d[idx[0]], d[idx[1]], d[idx[2]], d[idx[3]]};
    Mat3 Hc;
    if (!fitHomography(ss, dd, 4, Hc)) continue;
    int cnt = 0;
    for (int i = 0; i < n; i++) {
      DPt q = applyH(Hc, s[i].x, s[i].y);
      double e2 = (q.x - d[i].x) * (q.x - d[i].x) + (q.y - d[i].y) * (q.y - d[i].y);
      cur[i] = e2 <= thr * thr;
      cnt += cur[i];
    }
    if (cnt > bestCnt) {
      bestCnt = cnt;
      best = cur;
      if (bestCnt == n) break;
      double eps = 1.0 - (double)bestCnt / n, q = 1.0 - pow(1.0 - eps, 4);
      if (q > 1e-12 && q < 1.0) niters = std::min(niters, (int)ceil(log(1.0 - 0.995) / log(q)));
      else if (q >= 1.0) niters = 2000;
    }
  }
  if (bestCnt < 4) return false;
  std::vector<DPt> is, id;
  for (int i = 0; i < n; i++) if (best[i]) { is.push_back(s[i]); id.push_back(d[i]); }
  if (!fitHomography(is.data(), id.data(), (int)is.size(), H)) return false;
  if (is.size() > 4) refineHomography(is, id, H);
  return true;
}

// ===================================================================== morphology
// k x k rectangular erode / dilate on a 0/1 mask, in place. Running sums -> O(1) per pixel (no per-pixel window scan).
static void morphRect(uint8_t* m, int w, int h, bool erode, int k) {
  int r = k / 2;
  std::vector<uint8_t> row(w);
  for (int y = 0; y < h; y++) {                                   // horizontal pass
    uint8_t* line = m + (size_t)y * w;
    memcpy(row.data(), line, w);
    int sum = 0;
    for (int i = 0; i <= std::min(w - 1, r - 1); i++) sum += row[i];       // window of x = 0 minus its right edge
    for (int x = 0; x < w; x++) {
      if (x + r < w) sum += row[x + r];
      if (x - r - 1 >= 0) sum -= row[x - r - 1];
      int a = std::max(0, x - r), b = std::min(w - 1, x + r);
      line[x] = erode ? (sum == b - a + 1) : (sum > 0);
    }
  }
  std::vector<uint8_t> ring((size_t)(k + 1) * w);                 // vertical pass (rows y-r-1 .. y+r are needed)
  std::vector<int16_t> col(w, 0);
  int next = 0;
  for (int y = 0; y < h; y++) {
    int last = std::min(h - 1, y + r);
    while (next <= last) {
      const uint8_t* src = m + (size_t)next * w;
      memcpy(&ring[(size_t)(next % (k + 1)) * w], src, w);
      for (int x = 0; x < w; x++) col[x] += src[x];
      next++;
    }
    int drop = y - r - 1;
    if (drop >= 0 && y > r) {                                     // row leaving the window
      const uint8_t* old = &ring[(size_t)(drop % (k + 1)) * w];
      for (int x = 0; x < w; x++) col[x] -= old[x];
    }
    int a = std::max(0, y - r), cnt = last - a + 1;
    uint8_t* out = m + (size_t)y * w;
    if (erode) for (int x = 0; x < w; x++) out[x] = (col[x] == cnt);
    else for (int x = 0; x < w; x++) out[x] = (col[x] > 0);
  }
}

// 5x5 ellipse (cv2.getStructuringElement(MORPH_ELLIPSE, (5, 5))), one erode / dilate pass, borders ignored
static const uint8_t ELL5[5][5] = {{0, 0, 1, 0, 0}, {1, 1, 1, 1, 1}, {1, 1, 1, 1, 1}, {1, 1, 1, 1, 1}, {0, 0, 1, 0, 0}};
static void morphEll5(const uint8_t* in, uint8_t* out, int w, int h, bool erode) {
  if (erode) {
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
        uint8_t v = in[(size_t)y * w + x];
        for (int ky = 0; ky < 5 && v; ky++) {
          int yy = y + ky - 2;
          if (yy < 0 || yy >= h) continue;
          for (int kx = 0; kx < 5; kx++) {
            if (!ELL5[ky][kx]) continue;
            int xx = x + kx - 2;
            if (xx < 0 || xx >= w) continue;
            if (!in[(size_t)yy * w + xx]) { v = 0; break; }
          }
        }
        out[(size_t)y * w + x] = v;
      }
  } else {
    memset(out, 0, (size_t)w * h);
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
        if (!in[(size_t)y * w + x]) continue;
        for (int ky = 0; ky < 5; ky++) {
          int yy = y + ky - 2;
          if (yy < 0 || yy >= h) continue;
          for (int kx = 0; kx < 5; kx++) {
            int xx = x + kx - 2;
            if (ELL5[ky][kx] && xx >= 0 && xx < w) out[(size_t)yy * w + xx] = 1;
          }
        }
      }
  }
}

// ===================================================================== contours of a 0/1 mask (RETR_EXTERNAL equivalent)
struct Blob {
  double area = 0, hullArea = 0, cx = 0, cy = 0;
  std::vector<IPt> hull;                                          // convex hull of the contour
};

static void floodMark(uint8_t* m, int w, int h, int sx, int sy) {  // 8-connected, 1 -> 2
  std::vector<int> st;
  st.push_back(sy * w + sx);
  while (!st.empty()) {
    int idx = st.back();
    st.pop_back();
    int y = idx / w, x = idx % w;
    if (m[idx] != 1) continue;
    int xl = x, xr = x;
    while (xl > 0 && m[y * w + xl - 1] == 1) xl--;
    while (xr < w - 1 && m[y * w + xr + 1] == 1) xr++;
    for (int i = xl; i <= xr; i++) m[y * w + i] = 2;
    for (int dy = -1; dy <= 1; dy += 2) {
      int yy = y + dy;
      if (yy < 0 || yy >= h) continue;
      bool in = false;
      for (int i = std::max(0, xl - 1); i <= std::min(w - 1, xr + 1); i++) {
        bool fg = m[yy * w + i] == 1;
        if (fg && !in) { st.push_back(yy * w + i); in = true; }
        else if (!fg) in = false;
      }
    }
  }
}

static const int DX8[8] = {-1, -1, 0, 1, 1, 1, 0, -1};
static const int DY8[8] = {0, -1, -1, -1, 0, 1, 1, 1};

static void traceOuter(const uint8_t* m, int w, int h, int sx, int sy, std::vector<IPt>& pts) {
  auto fg = [&](int x, int y) { return x >= 0 && y >= 0 && x < w && y < h && m[(size_t)y * w + x] != 0; };
  int px = sx, py = sy, bdir = 0;                                 // the pixel west of the start is background
  bool haveFirst = false;
  IPt first = {0, 0};
  pts.push_back({px, py});
  for (long guard = 0; guard < 4L * w * h; guard++) {
    int found = -1, qx = 0, qy = 0;
    for (int k = 1; k <= 8; k++) {
      int d = (bdir + k) & 7;
      qx = px + DX8[d];
      qy = py + DY8[d];
      if (fg(qx, qy)) { found = d; break; }
    }
    if (found < 0) break;                                         // single pixel
    if (px == sx && py == sy && haveFirst && qx == first.x && qy == first.y) break;
    if (!haveFirst) { first = {qx, qy}; haveFirst = true; }
    int cx = px + DX8[(found + 7) & 7], cy = py + DY8[(found + 7) & 7];   // last background pixel looked at
    px = qx; py = qy;
    int vx = cx - px, vy = cy - py, nb = 0;
    for (int d = 0; d < 8; d++) if (DX8[d] == vx && DY8[d] == vy) { nb = d; break; }
    bdir = nb;
    pts.push_back({px, py});
  }
}

static double polyArea(const std::vector<IPt>& p) {
  double a = 0;
  for (size_t i = 0, n = p.size(); i < n; i++) { const IPt &u = p[i], &v = p[(i + 1) % n]; a += (double)u.x * v.y - (double)v.x * u.y; }
  return fabs(a) * 0.5;
}

template <class P>
static std::vector<P> convexHull(std::vector<P> pts) {            // Andrew's monotone chain
  std::sort(pts.begin(), pts.end(), [](const P& a, const P& b) { return a.x < b.x || (a.x == b.x && a.y < b.y); });
  pts.erase(std::unique(pts.begin(), pts.end(), [](const P& a, const P& b) { return a.x == b.x && a.y == b.y; }), pts.end());
  size_t n = pts.size();
  if (n < 3) return pts;
  std::vector<P> h(2 * n);
  size_t k = 0;
  auto cr = [](const P& o, const P& a, const P& b) { return ((double)a.x - o.x) * ((double)b.y - o.y) - ((double)a.y - o.y) * ((double)b.x - o.x); };
  for (size_t i = 0; i < n; i++) { while (k >= 2 && cr(h[k - 2], h[k - 1], pts[i]) <= 0) k--; h[k++] = pts[i]; }
  for (size_t i = n - 1, t = k + 1; i > 0; i--) { while (k >= t && cr(h[k - 2], h[k - 1], pts[i - 1]) <= 0) k--; h[k++] = pts[i - 1]; }
  h.resize(k - 1);
  return h;
}

static void findBlobs(uint8_t* m, int w, int h, std::vector<Blob>& out) {
  std::vector<IPt> pts;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      if (m[(size_t)y * w + x] != 1) continue;
      floodMark(m, w, h, x, y);
      pts.clear();
      traceOuter(m, w, h, x, y, pts);
      Blob b;
      double a2 = 0, mx = 0, my = 0;
      for (size_t i = 0, n = pts.size(); i < n; i++) {
        const IPt &u = pts[i], &v = pts[(i + 1) % n];
        double cr = (double)u.x * v.y - (double)v.x * u.y;
        a2 += cr; mx += (u.x + v.x) * cr; my += (u.y + v.y) * cr;
      }
      b.area = fabs(a2) * 0.5;
      if (fabs(a2) > 1e-9) { b.cx = mx / (3.0 * a2); b.cy = my / (3.0 * a2); }
      b.hull = convexHull(pts);
      b.hullArea = polyArea(b.hull);
      out.push_back(std::move(b));
    }
}

// ===================================================================== board finding
static bool orangeBlobs(const uint8_t* img, int w, int h, std::vector<Blob>& keep, double* cutOut) {
  const size_t N = (size_t)w * h;
  Buf mask(N);                                                      // first holds the saturation of orange candidates (0 = none)
  if (!mask.p) return false;
  int hist[256];
  memset(hist, 0, sizeof(hist));
  long cnt = 0;
  int nh = 0;
  const uint8_t* p = img;
  for (size_t i = 0; i < N; i++, p += 3) {
    int b = p[0], g = p[1], r = p[2];
    uint8_t cand = 0;
    if (r > 80 && r >= g && r >= b) {                               // only reddish, bright pixels can be warm or orange
      int H, S, V;
      bgr2hsv(b, g, r, H, S, V);
      if ((H <= 25 || H >= 172) && V > 80) { if (cnt % 7 == 0) { hist[S]++; nh++; } cnt++; }
      if (H >= 3 && H <= 25 && V >= 100 && S >= 45) cand = (uint8_t)S;   // the cut is never below 45
    }
    mask.p[i] = cand;
  }
  double cut = cutFromHist(hist, nh);
  if (cutOut) *cutOut = cut;
  int cutI = (int)lrint(cut);
  for (size_t i = 0; i < N; i++) mask.p[i] = mask.p[i] >= cutI ? 1 : 0;
  morphRect(mask.p, w, h, true, 9);                               // MORPH_OPEN 9x9: erode ...
  morphRect(mask.p, w, h, false, 9);                              // ... then dilate
  std::vector<Blob> all;
  findBlobs(mask.p, w, h, all);
  if (all.empty()) return true;
  std::vector<double> areas;
  for (auto& b : all) areas.push_back(b.area);
  std::vector<double> order(areas);
  std::sort(order.begin(), order.end(), std::greater<double>());
  int n = (int)order.size();
  int lo = std::min(3, std::max(n - 1, 0));
  std::vector<double> slice(order.begin() + lo, order.begin() + std::min(n, lo + 20));
  double ref = medianOf(slice);
  for (auto& b : all)
    if (0.15 * ref < b.area && b.area < 1.6 * ref && b.area > 0.002 * (double)w * h) keep.push_back(std::move(b));
  return true;
}

static double percentile(std::vector<double> v, double q) {       // np.percentile (linear)
  std::sort(v.begin(), v.end());
  double pos = q / 100.0 * (v.size() - 1);
  size_t lo = (size_t)floor(pos), hi = std::min(v.size() - 1, lo + 1);
  return v[lo] + (v[hi] - v[lo]) * (pos - lo);
}

static void orderCorners(const DPt* in, DPt* out) {               // TL, TR, BR, BL
  int iTL = 0, iTR = 0, iBR = 0, iBL = 0;
  double sMin = 1e300, sMax = -1e300, dMin = 1e300, dMax = -1e300;
  for (int i = 0; i < 4; i++) {
    double s = in[i].x + in[i].y, d = in[i].y - in[i].x;
    if (s < sMin) { sMin = s; iTL = i; }
    if (s > sMax) { sMax = s; iBR = i; }
    if (d < dMin) { dMin = d; iTR = i; }
    if (d > dMax) { dMax = d; iBL = i; }
  }
  out[0] = in[iTL]; out[1] = in[iTR]; out[2] = in[iBR]; out[3] = in[iBL];
}

static bool minAreaRect(const std::vector<DPt>& pts, DPt* corners) {
  std::vector<DPt> hull = convexHull(pts);
  size_t n = hull.size();
  if (n < 3) return false;
  double bestA = 1e300;
  for (size_t i = 0; i < n; i++) {
    DPt a = hull[i], b = hull[(i + 1) % n];
    double len = hypot(b.x - a.x, b.y - a.y);
    if (len < 1e-9) continue;
    double ux = (b.x - a.x) / len, uy = (b.y - a.y) / len, vx = -uy, vy = ux;
    double u0 = 1e300, u1 = -1e300, v0 = 1e300, v1 = -1e300;
    for (auto& p : hull) {
      double u = p.x * ux + p.y * uy, v = p.x * vx + p.y * vy;
      u0 = std::min(u0, u); u1 = std::max(u1, u); v0 = std::min(v0, v); v1 = std::max(v1, v);
    }
    double area = (u1 - u0) * (v1 - v0);
    if (area < bestA) {
      bestA = area;
      double us[4] = {u0, u1, u1, u0}, vs[4] = {v0, v0, v1, v1};
      for (int k = 0; k < 4; k++) corners[k] = {us[k] * ux + vs[k] * vx, us[k] * uy + vs[k] * vy};
    }
  }
  return bestA < 1e299;
}

static bool findBoardHomography(const uint8_t* img, int w, int h, Mat3& H, double* satCut) {
  std::vector<Blob> blobs;
  if (!orangeBlobs(img, w, h, blobs, satCut)) return false;
  if (blobs.size() < 12) return false;
  std::vector<DPt> all;
  for (auto& b : blobs) for (auto& p : b.hull) all.push_back({(double)p.x, (double)p.y});
  DPt box[4], c4[4];
  if (!minAreaRect(all, box)) return false;
  orderCorners(box, c4);
  const DPt dst[4] = {{0, 0}, {(double)WARP, 0}, {(double)WARP, (double)WARP}, {0, (double)WARP}};
  if (!fitHomography(c4, dst, 4, H)) return false;

  const double cell = WARP / 8.0;
  // whole_squares(): complete, unobstructed orange squares
  std::vector<const Blob*> fit;
  {
    std::vector<double> ar;
    for (auto& b : blobs) ar.push_back(b.area);
    double ref = percentile(ar, 75);
    for (auto& b : blobs) if (b.area >= 0.75 * ref && b.hullArea > 0 && b.area / b.hullArea >= 0.92) fit.push_back(&b);
  }
  if (fit.size() < 8) { fit.clear(); for (auto& b : blobs) fit.push_back(&b); }
  for (int pass = 0; pass < 3; pass++) {
    std::vector<DPt> cen;
    std::vector<int> ix, iy;
    for (auto* b : fit) {
      if (b->area <= 0) continue;
      DPt q = applyH(H, b->cx, b->cy);
      int i = (int)floor(q.x / cell), j = (int)floor(q.y / cell);
      if (i < 0 || i >= 8 || j < 0 || j >= 8) continue;
      cen.push_back({b->cx, b->cy});
      ix.push_back(i); iy.push_back(j);
    }
    if (cen.size() < 8) break;
    int par[2] = {0, 0};
    for (size_t k = 0; k < cen.size(); k++) par[(ix[k] + iy[k]) % 2]++;
    int parity = par[1] > par[0] ? 1 : 0;
    std::vector<DPt> src, ideal;
    for (size_t k = 0; k < cen.size(); k++)
      if ((ix[k] + iy[k]) % 2 == parity) { src.push_back(cen[k]); ideal.push_back({(ix[k] + 0.5) * cell, (iy[k] + 0.5) * cell}); }
    std::vector<DPt> warpedCen;                                        // python: centres seen through the current H
    for (auto& p : src) warpedCen.push_back(applyH(H, p.x, p.y));
    Mat3 Hr;
    if (!findHomographyRansac(warpedCen, ideal, cell * 0.15, Hr)) break;
    H = mul3(Hr, H);
  }
  return true;
}

// ===================================================================== warping (cv2.warpPerspective, bilinear, constant border 0)
struct Sampler {
  const uint8_t* src;
  int sw, sh;
  Mat3 M;                                                          // destination -> source
  float m0, m3, m6, rx, ry, rw;                                    // per-row base values
  Sampler(const uint8_t* s, int w, int h, const Mat3& fwd) : src(s), sw(w), sh(h) {
    invert3(fwd, M);
    m0 = (float)M.m[0]; m3 = (float)M.m[3]; m6 = (float)M.m[6]; rx = ry = rw = 0;
  }
  inline void row(int y) {
    rx = (float)(M.m[1] * y + M.m[2]);
    ry = (float)(M.m[4] * y + M.m[5]);
    rw = (float)(M.m[7] * y + M.m[8]);
  }
  // after row(y): sample column x. Returns the summed weight (0..32768) of the neighbours inside the photo.
  inline int at(int x, int* o) const {
    float W0 = rw + m6 * x;
    float W = W0 != 0.0f ? 32.0f / W0 : 0.0f;
    int X = (int)((rx + m0 * x) * W + 65536.5f) - 65536;           // round to 1/32 pixel (OpenCV INTER_TAB_SIZE)
    int Y = (int)((ry + m3 * x) * W + 65536.5f) - 65536;
    int sx = X >> 5, sy = Y >> 5, fx = X & 31, fy = Y & 31;
    int wgt[4] = {(32 - fx) * (32 - fy) * 32, fx * (32 - fy) * 32, (32 - fx) * fy * 32, fx * fy * 32};
    int acc0 = 0, acc1 = 0, acc2 = 0, wsum = 0;
    if ((unsigned)sx < (unsigned)(sw - 1) && (unsigned)sy < (unsigned)(sh - 1)) {      // common case: no bounds checks
      const uint8_t* p0 = src + ((size_t)sy * sw + sx) * 3;
      const uint8_t* p1 = p0 + (size_t)sw * 3;
      o[0] = (wgt[0] * p0[0] + wgt[1] * p0[3] + wgt[2] * p1[0] + wgt[3] * p1[3] + (1 << 14)) >> 15;
      o[1] = (wgt[0] * p0[1] + wgt[1] * p0[4] + wgt[2] * p1[1] + wgt[3] * p1[4] + (1 << 14)) >> 15;
      o[2] = (wgt[0] * p0[2] + wgt[1] * p0[5] + wgt[2] * p1[2] + wgt[3] * p1[5] + (1 << 14)) >> 15;
      return 32768;
    }
    for (int k = 0; k < 4; k++) {
      int xx = sx + (k & 1), yy = sy + (k >> 1);
      if (xx < 0 || yy < 0 || xx >= sw || yy >= sh) continue;
      const uint8_t* p = src + ((size_t)yy * sw + xx) * 3;
      acc0 += wgt[k] * p[0]; acc1 += wgt[k] * p[1]; acc2 += wgt[k] * p[2];
      wsum += wgt[k];
    }
    o[0] = (acc0 + (1 << 14)) >> 15; o[1] = (acc1 + (1 << 14)) >> 15; o[2] = (acc2 + (1 << 14)) >> 15;
    return wsum;
  }
};

static void warpBGR(const uint8_t* src, int sw, int sh, const Mat3& H, uint8_t* dst) {
  Sampler s(src, sw, sh, H);
  for (int y = 0; y < WARP; y++) {
    s.row(y);
    for (int x = 0; x < WARP; x++) {
      int o[3];
      s.at(x, o);
      uint8_t* d = dst + ((size_t)y * WARP + x) * 3;
      d[0] = (uint8_t)o[0]; d[1] = (uint8_t)o[1]; d[2] = (uint8_t)o[2];
    }
  }
}
static void warpGray(const uint8_t* src, int sw, int sh, const Mat3& H, uint8_t* dst) {
  Sampler s(src, sw, sh, H);
  for (int y = 0; y < WARP; y++) {
    s.row(y);
    for (int x = 0; x < WARP; x++) {
      int o[3];
      s.at(x, o);
      dst[(size_t)y * WARP + x] = (uint8_t)bgr2gray(o[0], o[1], o[2]);
    }
  }
}
static void toGray(const uint8_t* bgr, uint8_t* g, size_t n) {
  for (size_t i = 0; i < n; i++, bgr += 3) g[i] = (uint8_t)bgr2gray(bgr[0], bgr[1], bgr[2]);
}

// cv2.GaussianBlur(gray, (9, 9), 0), in place (integer kernel, weights sum to 65536; symmetric -> 5 multiplies per sum)
static void gaussBlur9(uint8_t* g, int w, int h) {
  const int K = 9, R = 4;
  double sigma = 0.3 * ((K - 1) * 0.5 - 1) + 0.8, kd[K], sum = 0;
  for (int i = 0; i < K; i++) { kd[i] = exp(-(i - R) * (i - R) / (2 * sigma * sigma)); sum += kd[i]; }
  int ker[K], ks = 0;
  for (int i = 0; i < K; i++) { ker[i] = (int)lrint(kd[i] / sum * 65536.0); ks += ker[i]; }
  ker[R] += 65536 - ks;
  const int k0 = ker[4], k1 = ker[3], k2 = ker[2], k3 = ker[1], k4 = ker[0];
  auto refl = [](int i, int n) { if (i < 0) i = -i; if (i >= n) i = 2 * (n - 1) - i; return i; };
  std::vector<uint8_t> cache((size_t)K * w), pad(w + 2 * R);        // horizontally blurred rows (8 bit, rounded)
  std::vector<int> tag(K, -1);
  for (int y = 0; y < h; y++) {
    for (int k = -R; k <= R; k++) {
      int ry = refl(y + k, h), slot = ry % K;
      if (tag[slot] == ry) continue;
      const uint8_t* line = g + (size_t)ry * w;
      memcpy(&pad[R], line, w);
      for (int i = 0; i < R; i++) { pad[R - 1 - i] = line[refl(-(i + 1), w)]; pad[R + w + i] = line[refl(w + i, w)]; }
      uint8_t* dst = &cache[(size_t)slot * w];
      const uint8_t* q = &pad[R];
      for (int x = 0; x < w; x++)
        dst[x] = (uint8_t)((k0 * q[x] + k1 * (q[x - 1] + q[x + 1]) + k2 * (q[x - 2] + q[x + 2]) + k3 * (q[x - 3] + q[x + 3]) + k4 * (q[x - 4] + q[x + 4]) + 32768) >> 16);
      tag[slot] = ry;
    }
    uint8_t* out = g + (size_t)y * w;
    const uint8_t* rc = &cache[(size_t)(y % K) * w];
    const uint8_t *r1a = &cache[(size_t)(refl(y - 1, h) % K) * w], *r1b = &cache[(size_t)(refl(y + 1, h) % K) * w];
    const uint8_t *r2a = &cache[(size_t)(refl(y - 2, h) % K) * w], *r2b = &cache[(size_t)(refl(y + 2, h) % K) * w];
    const uint8_t *r3a = &cache[(size_t)(refl(y - 3, h) % K) * w], *r3b = &cache[(size_t)(refl(y + 3, h) % K) * w];
    const uint8_t *r4a = &cache[(size_t)(refl(y - 4, h) % K) * w], *r4b = &cache[(size_t)(refl(y + 4, h) % K) * w];
    for (int x = 0; x < w; x++)
      out[x] = (uint8_t)((k0 * rc[x] + k1 * (r1a[x] + r1b[x]) + k2 * (r2a[x] + r2b[x]) + k3 * (r3a[x] + r3b[x]) + k4 * (r4a[x] + r4b[x]) + 32768) >> 16);
  }
}

// ===================================================================== checker pattern
static double checkerScore(const uint8_t* warped, double warpCut, int* parityOut) {
  const int cs = WARP / 8;
  double cut = 0.8 * warpCut;
  bool orangeLike[8][8];
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      static const double F[4][2] = {{0.12, 0.12}, {0.88, 0.12}, {0.12, 0.88}, {0.88, 0.88}};
      double sumPatch = 0;
      for (int k = 0; k < 4; k++) {
        int px = (int)(c * cs + F[k][0] * cs), py = (int)(r * cs + F[k][1] * cs);
        int ya = std::max(py - 4, 0), yb = std::min(py + 5, WARP), xa = std::max(px - 4, 0), xb = std::min(px + 5, WARP);
        int s = 0, cnt = 0;
        for (int yy = ya; yy < yb; yy++)
          for (int xx = xa; xx < xb; xx++) {
            const uint8_t* p = warped + ((size_t)yy * WARP + xx) * 3;
            int H, S, V;
            bgr2hsv(p[0], p[1], p[2], H, S, V);
            s += S; cnt++;
          }
        sumPatch += (double)s / cnt;
      }
      orangeLike[r][c] = (sumPatch / 4.0) > cut;
    }
  int m0 = 0, m1 = 0;
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      bool par = ((r + c) % 2) == 0;
      if (orangeLike[r][c] == par) m0++;
      if (orangeLike[r][c] == !par) m1++;
    }
  double s0 = m0 / 64.0, s1 = m1 / 64.0;
  *parityOut = (s0 >= s1) ? 0 : 1;
  return std::max(s0, s1);
}

// ===================================================================== hand in frame
static double handCheck(const uint8_t* img, int w, int h, const Mat3& H, int parity) {
  const int HB = 400, HP = 160, N = HB + 2 * HP;
  const double cs = HB / 8.0;
  Mat3 S = {{(double)HB / WARP, 0, (double)HP, 0, (double)HB / WARP, (double)HP, 0, 0, 1}};
  Mat3 Hc = mul3(S, H);
  Sampler smp(img, w, h, Hc);

  // The canvas geometry is separable: everything about column x (or row y) is computed once, in double, like numpy does.
  struct Axis { double b, f; int i; bool in; bool rimIn; bool innerF, cornF; };
  std::vector<Axis> ax(N);
  for (int x = 0; x < N; x++) {
    Axis a;
    a.b = (x - HP) / cs;
    a.i = (int)floor(a.b);
    a.f = a.b - a.i;
    a.in = a.b >= 0 && a.b < 8;
    a.rimIn = a.b > -0.25 && a.b < 8.25;
    a.innerF = a.f > 0.1 && a.f < 0.9;
    a.cornF = std::min(a.f, 1 - a.f) < 0.2;
    ax[x] = a;
  }

  // pass 1: reference colour = median of the sunlit white squares' corners
  std::vector<float> lum, pb, pg, pr;
  for (int y = 0; y < N; y++) {
    const Axis& ay = ax[y];
    if (!ay.in || !ay.innerF || !ay.cornF) continue;
    smp.row(y);
    for (int x = 0; x < N; x++) {
      const Axis& axx = ax[x];
      if (!axx.in || !axx.innerF || !axx.cornF) continue;
      if (((ay.i + axx.i) % 2) == parity) continue;                    // white squares only
      int o[3];
      smp.at(x, o);
      pb.push_back((float)o[0]); pg.push_back((float)o[1]); pr.push_back((float)o[2]);
      lum.push_back((float)o[0] + (float)o[1] + (float)o[2]);
    }
  }
  if (lum.empty()) return 99.0;
  std::vector<double> lumd(lum.begin(), lum.end());
  double p60 = percentile(lumd, 60);
  std::vector<double> mb, mg, mr;
  for (size_t i = 0; i < lum.size(); i++)
    if (lum[i] >= p60) { mb.push_back(pb[i]); mg.push_back(pg[i]); mr.push_back(pr[i]); }
  float scale[3] = {(float)(200.0 / std::max(medianOf(mb), 1.0)), (float)(200.0 / std::max(medianOf(mg), 1.0)), (float)(200.0 / std::max(medianOf(mr), 1.0))};

  // pass 2: skin colour only on white squares and outside the board
  Buf skin((size_t)N * N), tmp((size_t)N * N), dil((size_t)N * N);
  if (!skin.p || !tmp.p || !dil.p) return 99.0;
  memset(skin.p, 0, (size_t)N * N);
  for (int y = 0; y < N; y++) {
    const Axis& ay = ax[y];
    smp.row(y);
    for (int x = 0; x < N; x++) {
      const Axis& axx = ax[x];
      bool onb = axx.in && ay.in;
      bool whitesq = onb && (((ay.i + axx.i) % 2) != parity);
      bool inner = axx.innerF && ay.innerF;
      bool rim = axx.rimIn && ay.rimIn && !onb;
      bool look = (whitesq && inner) || (!onb && !rim);
      if (!look) continue;
      int o[3];
      int wsum = smp.at(x, o);
      if (((255 * wsum + (1 << 14)) >> 15) <= 0) continue;             // outside the photo (valid mask)
      int c[3];
      for (int k = 0; k < 3; k++) {
        float v = (float)o[k] * scale[k];
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        c[k] = (int)v;                                                 // astype(np.uint8) truncates
      }
      int Y = (c[0] * 1868 + c[1] * 9617 + c[2] * 4899 + (1 << 13)) >> 14;
      int Cr = ((c[2] - Y) * 11682 + (128 << 14) + (1 << 13)) >> 14;
      int Cb = ((c[0] - Y) * 9241 + (128 << 14) + (1 << 13)) >> 14;
      if (Cr < 138 || Cr > 180 || Cb < 77 || Cb > 125) continue;
      int Hh, Ss, V;
      bgr2hsv(c[0], c[1], c[2], Hh, Ss, V);
      bool isSkin = Ss >= 38 && Ss <= 200 && V >= 60 && (Hh <= 22 || Hh >= 172);
      skin.p[(size_t)y * N + x] = isSkin ? 1 : 0;
    }
  }
  // open (erode, dilate) with the 5x5 ellipse -> m ; dilate m three times -> dil
  morphEll5(skin.p, tmp.p, N, N, true);
  morphEll5(tmp.p, skin.p, N, N, false);                               // skin.p = m
  memcpy(dil.p, skin.p, (size_t)N * N);
  for (int i = 0; i < 3; i++) { morphEll5(dil.p, tmp.p, N, N, false); memcpy(dil.p, tmp.p, (size_t)N * N); }
  // connected components of the dilated mask; keep those holding >= a quarter square of skin
  double total = 0;
  std::vector<int> st;
  for (int y0 = 0; y0 < N; y0++)
    for (int x0 = 0; x0 < N; x0++) {
      if (dil.p[(size_t)y0 * N + x0] != 1) continue;
      long count = 0;
      st.clear();
      st.push_back(y0 * N + x0);
      while (!st.empty()) {
        int idx = st.back();
        st.pop_back();
        int y = idx / N, x = idx % N;
        if (dil.p[idx] != 1) continue;
        int xl = x, xr = x;
        while (xl > 0 && dil.p[y * N + xl - 1] == 1) xl--;
        while (xr < N - 1 && dil.p[y * N + xr + 1] == 1) xr++;
        for (int i = xl; i <= xr; i++) { dil.p[y * N + i] = 2; count += skin.p[y * N + i]; }
        for (int dy = -1; dy <= 1; dy += 2) {
          int yy = y + dy;
          if (yy < 0 || yy >= N) continue;
          bool in = false;
          for (int i = std::max(0, xl - 1); i <= std::min(N - 1, xr + 1); i++) {
            bool fg = dil.p[yy * N + i] == 1;
            if (fg && !in) { st.push_back(yy * N + i); in = true; }
            else if (!fg) in = false;
          }
        }
      }
      if (count >= 0.25 * cs * cs) total += count;
    }
  return total / (cs * cs);
}

// ===================================================================== occupancy (per square)
struct Sq {
  bool occ = false, unsure = false;
  float conf = 0, score = 0;
  char side = 0;                                                       // 'w' / 'b' / 0
};

struct Masks {                                                         // 100x100 cell masks
  uint8_t in22[10000], corner[10000];
  uint8_t in24f[10000], in28f[10000], cornerF[10000];                  // float32 versions (add_piece_side / colour mode)
  Masks() {
    const int cs = 100;
    for (int y = 0; y < cs; y++)
      for (int x = 0; x < cs; x++) {
        int i = y * cs + x;
        in22[i] = (hypot(x - cs / 2.0, y - cs / 2.0) / cs) < 0.22;
        corner[i] = (std::min(x, cs - 1 - x) < 0.16 * cs) && (std::min(y, cs - 1 - y) < 0.16 * cs);
        float rad = hypotf((float)x - 50.0f, (float)y - 50.0f) / 100.0f;
        in24f[i] = rad < 0.24f;
        in28f[i] = rad < 0.28f;
        cornerF[i] = (std::min(x, cs - 1 - x) / 100.0f < 0.16f) && (std::min(y, cs - 1 - y) / 100.0f < 0.16f);
      }
  }
};
static const Masks& masks() { static Masks m; return m; }

static void cellHSV(const uint8_t* warped, int r, int c, uint8_t* H, uint8_t* S, uint8_t* V) {
  for (int y = 0; y < 100; y++)
    for (int x = 0; x < 100; x++) {
      const uint8_t* p = warped + ((size_t)(r * 100 + y) * WARP + c * 100 + x) * 3;
      int h, s, v;
      bgr2hsv(p[0], p[1], p[2], h, s, v);
      int i = y * 100 + x;
      H[i] = (uint8_t)h; S[i] = (uint8_t)s; V[i] = (uint8_t)v;
    }
}
static void cellGray(const uint8_t* warped, int r, int c, uint8_t* G) {
  for (int y = 0; y < 100; y++)
    for (int x = 0; x < 100; x++) {
      const uint8_t* p = warped + ((size_t)(r * 100 + y) * WARP + c * 100 + x) * 3;
      G[y * 100 + x] = (uint8_t)bgr2gray(p[0], p[1], p[2]);
    }
}
static double cornerMedian(const uint8_t* a, const uint8_t* mask) {
  std::vector<double> v;
  v.reserve(1100);
  for (int i = 0; i < 10000; i++) if (mask[i]) v.push_back(a[i]);
  return medianOf(v);
}

static void finishSq(Sq& q, double score, bool occ) {
  double conf = round2(std::min(1.0, fabs(score - 1.0) / 0.5));
  q.occ = occ; q.conf = (float)conf; q.score = (float)round2(score); q.unsure = conf < 0.2;
}

// classic mode, ESP-cam path: esp_orange_square / esp_white_squares / add_piece_side
static void analyzeClassicEsp(const uint8_t* warped, int parity, Sq* sq) {
  const Masks& M = masks();
  std::vector<uint8_t> A(30000);
  uint8_t *Hc = &A[0], *Sc = &A[10000], *Vc = &A[20000];
  std::vector<uint8_t> G(10000);
  std::vector<double> cornerMed;                                       // for add_piece_side's reference
  std::vector<uint8_t> Gall(10000);
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      Sq& q = sq[r * 8 + c];
      if ((r + c) % 2 == parity) {                                     // orange square
        cellHSV(warped, r, c, Hc, Sc, Vc);
        double sref = cornerMedian(Sc, M.corner) + 1, vref = cornerMedian(Vc, M.corner) + 1;
        long ss = 0, vs = 0;
        int n = 0;
        for (int i = 0; i < 10000; i++) if (M.in22[i]) { ss += Sc[i]; vs += Vc[i]; n++; }
        double pale = 1.0 - ((double)ss / n) / sref, dim = 1.0 - ((double)vs / n) / vref;
        double score = std::max(pale / 0.30, dim / 0.15);
        finishSq(q, score, score >= 1.0);
      } else {                                                         // white square
        cellGray(warped, r, c, G.data());
        double ref = cornerMedian(G.data(), M.corner) + 1;
        long sum = 0, sum2 = 0;
        int n = 0;
        for (int i = 0; i < 10000; i++) if (M.in22[i]) { sum += G[i]; sum2 += (long)G[i] * G[i]; n++; }
        double mean = (double)sum / n, var = std::max(0.0, (double)sum2 / n - mean * mean);
        double dim = 1.0 - mean / ref, tex = sqrt(var) / ref * 100.0;
        double score = std::max(dim / 0.15, tex / 2.5);
        finishSq(q, score, score >= 1.0);
        cornerMed.push_back(cornerMedian(G.data(), M.corner));
      }
    }
  // add_piece_side: dark share of the centre vs. the white squares' corner brightness
  double ref = medianOf(cornerMed) + 1;
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      Sq& q = sq[r * 8 + c];
      if (!q.occ) { q.side = 0; continue; }
      cellGray(warped, r, c, G.data());
      int dark = 0, n = 0, darkBelow = (int)ceil(0.45 * ref);           // G < 0.45*ref  <=>  G < ceil(0.45*ref) for integer G
      for (int i = 0; i < 10000; i++) if (M.in28f[i]) { n++; if (G[i] < darkBelow) dark++; }
      double d = (double)dark / n;
      q.side = d >= 0.43 ? 'b' : 'w';
    }
}

// colour mode: analyze_occupancy_color
static void analyzeColor(const uint8_t* warped, int parity, double warpCut, Sq* sq) {
  const Masks& M = masks();
  std::vector<uint8_t> A(30000);
  uint8_t *Hc = &A[0], *Sc = &A[10000], *Vc = &A[20000];
  std::vector<double> refV, refS;
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      if ((r + c) % 2 == parity) continue;
      cellHSV(warped, r, c, Hc, Sc, Vc);
      refV.push_back(cornerMedian(Vc, M.cornerF));
      refS.push_back(cornerMedian(Sc, M.cornerF));
    }
  double refVm = medianOf(refV), refSm = medianOf(refS);
  double sCut = 0.85 * warpCut;
  double sMax = std::max(std::min(55.0, 0.8 * sCut), refSm + 25.0);
  double vMin = 0.38 * refVm;
  const int sMaxI = (int)ceil(sMax);                                   // S < sMax   <=>  S < ceil(sMax)
  const int sCutI = (int)floor(sCut);                                  // S > sCut   <=>  S > floor(sCut)
  const int vMinI = (int)floor(vMin);                                  // V > vMin   <=>  V > floor(vMin)
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      cellHSV(warped, r, c, Hc, Sc, Vc);
      bool orangeSq = (r + c) % 2 == parity;
      int boardN = 0, darkN = 0, paintN = 0, n = 0;
      for (int i = 0; i < 10000; i++) {
        if (!M.in24f[i]) continue;
        n++;
        bool plain = (Sc[i] < sMaxI) && (Vc[i] > vMinI);
        bool board = plain;
        if (orangeSq) board = (Hc[i] >= 3 && Hc[i] <= 25 && Sc[i] > sCutI && Vc[i] > vMinI) || plain;
        if (board) boardN++;
        else if (Vc[i] <= vMinI) darkN++;
        else paintN++;
      }
      double nonBoard = 1.0 - (double)boardN / n;
      Sq& q = sq[r * 8 + c];
      q.occ = nonBoard >= 0.25;
      q.conf = (float)round2(std::min(1.0, fabs(nonBoard - 0.25) / 0.2));
      q.score = (float)round2(nonBoard);
      q.unsure = nonBoard > 0.12 && nonBoard < 0.45;
      q.side = 0;
      double dark = (double)darkN / n, paint = (double)paintN / n;
      if (q.occ && (dark + paint) > 0) {
        double lead = std::max(dark, paint), other = std::min(dark, paint);
        if (other <= 0.6 * lead) q.side = paint > dark ? 'w' : 'b';
      }
    }
}

static void analyzeOccupancy(const uint8_t* warped, int parity, double warpCut, Mode mode, Sq* sq) {
  if (mode == MODE_COLOR) analyzeColor(warped, parity, warpCut, sq);
  else analyzeClassicEsp(warped, parity, sq);
}

// ===================================================================== to game coordinates
static void toGame(const Sq* sq, const Config& cfg, Result& out) {
  Sq view[8][8];
  for (int i = 0; i < 8; i++) for (int j = 0; j < 8; j++) view[i][j] = sq[i * 8 + j];
  for (int t = 0; t < (cfg.rotate / 90) % 4; t++) {
    Sq nv[8][8];
    for (int i = 0; i < 8; i++) for (int j = 0; j < 8; j++) nv[i][j] = view[j][7 - i];
    memcpy(view, nv, sizeof(view));
  }
  for (int rank = 0; rank < 8; rank++)
    for (int file = 0; file < 8; file++) {
      int f = cfg.flipFiles ? 7 - file : file, r = cfg.flipRanks ? 7 - rank : rank;
      const Sq& q = view[7 - r][f];
      int i = rank * 8 + file;
      out.occ[i] = q.occ ? '1' : '0';
      out.unsure[i] = q.unsure ? '1' : '0';
      out.col[i] = !q.occ ? '-' : (q.side ? (char)toupper(q.side) : '?');
    }
  out.occ[64] = out.unsure[64] = out.col[64] = 0;
}

// ===================================================================== debug picture (wvis in the Python code)
static uint8_t* g_debug = nullptr;

static void drawDebug(uint8_t* wb, const Sq* sq) {
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      const Sq& q = sq[r * 8 + c];
      uint8_t col[3] = {0, 200, 0};
      if (q.unsure) { col[0] = 0; col[1] = 200; col[2] = 255; }
      else if (q.occ) { col[0] = 0; col[1] = 0; col[2] = 255; }
      for (int y = r * 100 + 4; y <= r * 100 + 28; y++)
        for (int x = c * 100 + 4; x <= c * 100 + 28; x++) memcpy(wb + ((size_t)y * WARP + x) * 3, col, 3);
    }
  for (int i = 0; i < 9; i++)
    for (int t = 0; t < WARP; t++)
      for (int k = 0; k < 2; k++) {
        int a = std::min(WARP - 1, i * 100 + k);
        static const uint8_t mg[3] = {255, 0, 255};
        memcpy(wb + ((size_t)a * WARP + t) * 3, mg, 3);
        memcpy(wb + ((size_t)t * WARP + a) * 3, mg, 3);
      }
}

static void setReason(Result& r, const char* longMsg, const char* shortMsg) {
  r.ok = false;
  snprintf(r.reason, sizeof(r.reason), "%s", longMsg);
  snprintf(r.shortReason, sizeof(r.shortReason), "%s", shortMsg);
}

static void swapRB(uint8_t* p, size_t pixels) { for (size_t i = 0; i < pixels; i++, p += 3) std::swap(p[0], p[2]); }

}  // namespace

// ===================================================================== public API
const uint8_t* debugImage(int* w, int* h) {
  if (!g_debug) return nullptr;
  if (w) *w = WARP;
  if (h) *h = WARP;
  return g_debug;
}

Status analyzeFrame(const uint8_t* bgr, int w, int h, const Config& cfg, Result& out, Diag* diag) {
  memset(&out, 0, sizeof(out));
  Mat3 H;
  double photoCut = 0;
  if (!findBoardHomography(bgr, w, h, H, &photoCut)) { setReason(out, "board not found", "Board not found"); return ST_FAIL; }
  Buf warped((size_t)WARP * WARP * 3);
  if (!warped.p) { setReason(out, "out of memory", "Scan failed"); return ST_FAIL; }
  warpBGR(bgr, w, h, H, warped.p);
  double warpCut = orangeSatCut(warped.p, WARP, WARP);
  int parity = 0;
  double score = checkerScore(warped.p, warpCut, &parity);
  double hand = handCheck(bgr, w, h, H, parity);
  if (diag) {
    memcpy(diag->H, H.m, sizeof(diag->H));
    diag->photoSatCut = photoCut; diag->warpSatCut = warpCut; diag->handArea = hand; diag->parity = parity;
  }
  out.checker = (float)(round(score * 1000.0) / 1000.0);
  if (hand >= cfg.handMin) { setReason(out, "hand in frame", "Hand in frame"); return ST_HAND; }
  Sq sq[64];
  analyzeOccupancy(warped.p, parity, warpCut, cfg.mode, sq);
  toGame(sq, cfg, out);
  if (diag)
    for (int i = 0; i < 64; i++) {
      diag->conf[i] = sq[i].conf; diag->score[i] = sq[i].score; diag->side[i] = sq[i].side;
      diag->occPy[i] = sq[i].occ ? '1' : '0'; diag->unsurePy[i] = sq[i].unsure ? '1' : '0';
    }
  out.ok = score >= 0.97;
  if (!out.ok) setReason(out, "checker match too low (grid misaligned)", "Grid unclear");
  return score >= 0.97 ? ST_OK : ST_CHECK;
}

static Timing g_tm;
const Timing& lastTiming() { return g_tm; }

namespace {
// Frame A's whole job (find board, warp to gray, blur). Runs on core 0 in dual-core mode.
struct FrameAJob {
  const uint8_t* img;
  int w, h;
  uint8_t* wa;                                                         // WARP*WARP gray, blurred when done
  Buf* imgOwner;                                                       // frame A pixels are freed as soon as they are warped
  bool ok;
  uint32_t tFind, tWarp, tBlur;
  std::atomic<bool> imgFreed;                                          // set once frame A's big buffer is back in the pool
};
static void runFrameA(FrameAJob* j) {
  uint32_t t0 = BV_NOW_US();
  Mat3 Ha;
  j->ok = findBoardHomography(j->img, j->w, j->h, Ha, nullptr);
  uint32_t t1 = BV_NOW_US();
  j->tFind = t1 - t0;
  BV_YIELD();                                                          // let the idle task run (watchdog)
  if (j->ok) warpGray(j->img, j->w, j->h, Ha, j->wa);
  uint32_t t2 = BV_NOW_US();
  j->tWarp = t2 - t1;
  if (j->imgOwner) j->imgOwner->release();
  j->imgFreed.store(true);
  BV_YIELD();
  if (j->ok) gaussBlur9(j->wa, WARP, WARP);
  j->tBlur = BV_NOW_US() - t2;
}
#ifdef ARDUINO
struct Launch { FrameAJob* job; SemaphoreHandle_t done; };
static void jobTrampoline(void* p) {
  Launch* L = (Launch*)p;
  runFrameA(L->job);
  xSemaphoreGive(L->done);
  vTaskDelete(NULL);
}
static void startJob(Launch& L, FrameAJob* job) {
  L.job = job;
  L.done = xSemaphoreCreateBinary();
  // priority 1 (same as loop()): at 0 the job would share core 0 with the idle task and run at half speed.
  // runFrameA() yields between its stages so the idle task still feeds the watchdog; WiFi tasks run above it.
  if (xTaskCreatePinnedToCore(jobTrampoline, "bvFrameA", 16384, &L, 1, NULL, 0) != pdPASS) {
    runFrameA(job);
    xSemaphoreGive(L.done);
  }
}
static void waitJob(Launch& L) {
  xSemaphoreTake(L.done, portMAX_DELAY);
  vSemaphoreDelete(L.done);
}
#else
struct Launch { FrameAJob* job; std::thread th; };
static void startJob(Launch& L, FrameAJob* job) { L.job = job; L.th = std::thread(runFrameA, job); }
static void waitJob(Launch& L) { L.th.join(); }
#endif
}  // namespace

bool scan(GrabFn grab, void* ctx, const Config& cfg, Result& out) {
  memset(&out, 0, sizeof(out));
  memset(&g_tm, 0, sizeof(g_tm));
  const uint32_t tScan = BV_NOW_US();
  free(g_debug);
  g_debug = nullptr;

  const size_t frameBytes = (size_t)cfg.maxW * cfg.maxH * 3;
  Buf img(frameBytes);                                                 // frame A (serial mode: also frame B)
  Buf imgB;                                                            // frame B in dual-core mode
  Buf warped;                                                          // allocated just before it is needed
  if (!img.p) { BV_LOG("[vision] OUT OF MEMORY allocating frame buffer: PSRAM free %u\n", (unsigned)BV_FREE_PSRAM()); setReason(out, "out of memory", "Scan failed"); return false; }

  static int rbOrder = -1;                                             // -1 unknown, 0 decoder gives BGR, 1 gives RGB (swap)
  // Dual-core needs the colour order known (first scan after boot is serial) and ~7.3 MB of PSRAM at the peak.
  bool dual = false;
  if (cfg.dualCore && rbOrder >= 0 && BV_FREE_PSRAM() >= frameBytes + 4 * (size_t)WARP * WARP + 300000 && imgB.alloc(frameBytes)) dual = true;
  BV_LOG("[vision] mode: %s\n", dual ? "dual-core (frame A on core 0)" : "single-core");

  char lastMsg[64] = "no frame";
  const char* lastShort = "Camera error";
  auto oom = [&](const char* what) {
    BV_LOG("[vision] OUT OF MEMORY allocating %s: PSRAM free %u, largest block %u\n", what, (unsigned)BV_FREE_PSRAM(), (unsigned)BV_LARGEST_PSRAM());
    setReason(out, "out of memory", "Scan failed");
    return false;
  };

  Timing at;                                                           // timing of the current attempt
  memset(&at, 0, sizeof(at));
  uint32_t tp = 0;
  auto lap = [&](uint32_t& slot) { uint32_t n = BV_NOW_US(); slot += n - tp; tp = n; };
  auto report = [&](int attempt, const char* result) {                 // one line per attempt + add to the scan totals
    BV_LOG("[TIME] attempt %d (ms): grabA %.0f findA %.0f warpA %.0f blurA %.0f | grabB %.0f findB %.0f warpB %.0f | stallA %.0f motion %.0f checker %.0f hand %.0f | wait %.0f -> %s\n",
           attempt, at.grabA / 1000.0, at.findA / 1000.0, at.warpA / 1000.0, at.blurA / 1000.0, at.grabB / 1000.0, at.findB / 1000.0,
           at.warpB / 1000.0, at.stallA / 1000.0, at.motion / 1000.0, at.checker / 1000.0, at.hand / 1000.0, at.wait / 1000.0, result);
    g_tm.grabA += at.grabA; g_tm.findA += at.findA; g_tm.warpA += at.warpA; g_tm.blurA += at.blurA; g_tm.stallA += at.stallA; g_tm.wait += at.wait;
    g_tm.grabB += at.grabB; g_tm.findB += at.findB; g_tm.warpB += at.warpB;
    g_tm.motion += at.motion; g_tm.checker += at.checker; g_tm.hand += at.hand;
    g_tm.attempts = attempt;
    memset(&at, 0, sizeof(at));
  };
  auto fail = [&](int attempt, const char* msg, const char* shortMsg) {
    snprintf(lastMsg, sizeof(lastMsg), "%s", msg);
    lastShort = shortMsg;
    BV_LOG("[vision] retake %d: %s\n", attempt, msg);
    tp = BV_NOW_US();
    BV_DELAY_MS((int)(cfg.waitS * 1000));
    lap(at.wait);
    report(attempt, msg);
  };
  auto getFrame = [&](uint8_t* buf, int* w, int* h) {
    if (!grab(buf, cfg.maxW, cfg.maxH, w, h, ctx)) return false;
    if (rbOrder == 1) swapRB(buf, (size_t)*w * *h);
    return true;
  };
  auto find = [&](uint8_t* buf, int w, int h, Mat3& H) {
    if (findBoardHomography(buf, w, h, H, nullptr)) { if (rbOrder < 0) rbOrder = 0; return true; }
    if (rbOrder < 0) {                                                 // maybe the decoder delivers RGB instead of BGR
      swapRB(buf, (size_t)w * h);
      if (findBoardHomography(buf, w, h, H, nullptr)) { rbOrder = 1; BV_LOG("[vision] decoder gives RGB, swapping R/B\n"); return true; }
      swapRB(buf, (size_t)w * h);
    }
    return false;
  };

  for (int attempt = 1; attempt <= cfg.tries; attempt++) {
    int w = 0, h = 0;
    memset(&at, 0, sizeof(at));
    if (dual && !img.p && !img.alloc(frameBytes)) return oom("frame A");
    Buf wa((size_t)WARP * WARP);
    if (!wa.p) return oom("motion picture A");
    uint8_t* cur = img.p;                                              // pixels of frame B
    Mat3 H;
    bool aBlurred = false;

    if (dual) {
      // ---- frame A: decoded here, everything else about it happens on core 0
      tp = BV_NOW_US();
      bool haveA = getFrame(img.p, &w, &h);
      lap(at.grabA);
      if (!haveA) { fail(attempt, "camera returned no frame", "Camera error"); continue; }
      FrameAJob job;
      job.img = img.p; job.w = w; job.h = h; job.wa = wa.p; job.imgOwner = &img; job.ok = false;
      job.tFind = job.tWarp = job.tBlur = 0; job.imgFreed.store(false);
      Launch L;
      startJob(L, &job);
      bool joined = false;
      auto joinA = [&]() {
        if (joined) return;
        uint32_t t0 = BV_NOW_US();
        waitJob(L);
        joined = true;
        at.stallA += BV_NOW_US() - t0;
        at.findA = job.tFind; at.warpA = job.tWarp; at.blurA = job.tBlur;
        tp = BV_NOW_US();
      };
      // ---- frame B, in parallel
      int wB = 0, hB = 0;
      tp = BV_NOW_US();
      bool haveB = getFrame(imgB.p, &wB, &hB);
      lap(at.grabB);
      if (!haveB) { joinA(); fail(attempt, "camera returned no frame", "Camera error"); continue; }
      bool hbOk = findBoardHomography(imgB.p, wB, hB, H, nullptr);
      lap(at.findB);
      if (!hbOk) { joinA(); fail(attempt, "board not found (covered?)", "Board not found"); continue; }
      // The flat-board buffer needs one big contiguous block: wait until core 0 has freed frame A's pixels (~at the same time).
      while (!job.imgFreed.load()) { BV_YIELD(); }
      lap(at.stallA);
      if (!warped.p && !warped.alloc((size_t)WARP * WARP * 3)) { joinA(); return oom("flat board buffer"); }
      warpBGR(imgB.p, wB, hB, H, warped.p);
      lap(at.warpB);
      joinA();                                                         // blur of frame A done
      if (!job.ok) { fail(attempt, "board not found (covered?)", "Board not found"); continue; }
      cur = imgB.p; w = wB; h = hB;
      aBlurred = true;
    } else {
      // ---- frame A: only its flat gray picture is kept (for the motion check)
      tp = BV_NOW_US();
      bool haveA = getFrame(img.p, &w, &h);
      lap(at.grabA);
      bool haOk = false;
      if (haveA) {
        Mat3 Ha;
        haOk = find(img.p, w, h, Ha);
        lap(at.findA);
        if (haOk) warpGray(img.p, w, h, Ha, wa.p);
        lap(at.warpA);
      }
      if (cfg.frameGapMs > 0) BV_DELAY_MS(cfg.frameGapMs);
      lap(at.wait);
      // ---- frame B: the one that gets analysed
      if (!haveA || !getFrame(img.p, &w, &h)) { lap(at.grabB); fail(attempt, "camera returned no frame", "Camera error"); continue; }
      lap(at.grabB);
      bool hbOk = haOk && find(img.p, w, h, H);
      lap(at.findB);
      if (!hbOk) { fail(attempt, "board not found (covered?)", "Board not found"); continue; }
      if (!warped.p && !warped.alloc((size_t)WARP * WARP * 3)) return oom("flat board buffer");
      warpBGR(img.p, w, h, H, warped.p);
      lap(at.warpB);
    }

    // ---- motion: the two frames must match on the board
    {
      tp = BV_NOW_US();
      Buf wbg((size_t)WARP * WARP);
      if (!wbg.p) return oom("motion picture B");
      toGray(warped.p, wbg.p, (size_t)WARP * WARP);
      if (!aBlurred) gaussBlur9(wa.p, WARP, WARP);
      gaussBlur9(wbg.p, WARP, WARP);
      long moved = 0;
      for (size_t i = 0, N = (size_t)WARP * WARP; i < N; i++) if (abs((int)wa.p[i] - (int)wbg.p[i]) > 25) moved++;
      double frac = (double)moved / ((double)WARP * WARP);
      lap(at.motion);
      if (frac > 0.01) {
        char m[64];
        snprintf(m, sizeof(m), "something is moving (%.1f%% of board)", frac * 100.0);
        fail(attempt, m, "Hold still");
        continue;
      }
    }
    wa.release();

    // ---- checker pattern
    tp = BV_NOW_US();
    double warpCut = orangeSatCut(warped.p, WARP, WARP);
    int parity = 0;
    double score = checkerScore(warped.p, warpCut, &parity);
    lap(at.checker);
    if (score < 0.97) {
      char m[64];
      snprintf(m, sizeof(m), "checker match %.0f%%", score * 100.0);
      fail(attempt, m, "Grid unclear");
      continue;
    }
    // ---- hand
    double hand = handCheck(cur, w, h, H, parity);
    lap(at.hand);
    if (hand >= cfg.handMin) {
      char m[64];
      snprintf(m, sizeof(m), "hand in frame (%.1f squares of skin)", hand);
      fail(attempt, m, "Hand in frame");
      continue;
    }
    report(attempt, "clear board");
    // ---- clear board: analyse it
    img.release();                                                     // the photos are no longer needed
    imgB.release();
    tp = BV_NOW_US();
    Sq sq[64];
    analyzeOccupancy(warped.p, parity, warpCut, cfg.mode, sq);
    toGame(sq, cfg, out);
    lap(g_tm.occupancy);
    out.checker = (float)(round(score * 1000.0) / 1000.0);
    out.ok = true;
    drawDebug(warped.p, sq);
    lap(g_tm.debug);
    g_debug = warped.p;                                                // keep it for debugImage()
    warped.p = nullptr;
    g_tm.total = BV_NOW_US() - tScan;
    return true;
  }
  g_tm.total = BV_NOW_US() - tScan;
  setReason(out, lastMsg, lastShort);
  return false;
}

}  // namespace bv