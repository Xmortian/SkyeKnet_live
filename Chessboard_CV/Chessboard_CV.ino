// if lichess not work; Need to implement difficulty matrix, either through website or other methods ( done )
// FEN breaks when castling ( works now )
// FEN breaks when es passant present  ( works now )
// Rook does not move when castle with AI BLACK, only king moves two squares, possible error in move generation (Fixed but need checking)
// Need to add AI confirm button ( At very last)
// Add winchance ( .winChance) and show on LED
// Need to fix AI wrong move, detection works for now, but Re move does not. ( done )
// Need to check Pawn promotion FEN
// Need to fix the wifi save; need to save the wifi credentials everytime even when need to only save the game sets
// Test for serial monitor crashes
// Stalemate has been added
// 50 mv has been added (Needs checking)

/// Reed Switch debouding problem if any? — three layered approaches:
//Temporal debounce — only accept a state change after the new state has been stable for 20–30ms continuously. If it flickers back within that window, restart the timer. This is the most important one.
//Confirmation sampling — read each switch 3 times in quick succession (maybe 5ms apart). Only accept the reading if all 3 agree. This catches fast bounces the temporal debounce might miss.
//State hysteresis — a square only transitions from "occupied" to "empty" if it reads empty for several consecutive loop iterations, not just one. Same for empty to occupied. This is your last line of defense against slow drift or weak magnets near the edge of detection range.
//Practical recommendation for your specific setup:
//Reed switches are actually less bouncy than mechanical push buttons — typically 5–15ms. So a simple 20ms temporal debounce per-square is probably sufficient. The confirmation sampling adds maybe 15ms of latency which is imperceptible to a human chess player but eliminates virtually all false reads.
/// Bug of LED sequece has, need fixing (fixed)
// Enpassant pawn when no enpassant 
// Need to change LED colors from gzeen as they are identical with the board color

#define NUM_ROWS 8
#define NUM_COLS 8
#define LED_COUNT 136
#define LEDS_PER_ROW 17
#define LED_BRIGHTNESS 50
#define LED_PIN 2
#define WOKWI_TEST_MODE false   // true = no camera: scans come from Serial commands (LIFT/PLACE/MOVE)
#define FASTLED_INTERNAL
#define ARDUINOJSON_ENABLE_ARDUINO_STRING 1
// Which AI web service is asked first: 1 = stockfish.online, 2 = chess-api.com (the other one is the backup)
#define PRIMARY_ENGINE 1


#define BTN_P1 21      // remapped (camera uses GPIO 4-13, 15-18; PSRAM uses 33-37)
#define BTN_P2 47

// --- AI Configuration ---
bool isAIPlaying = true; // TRUE for AI mode

#include <math.h>
#include <ArduinoJson.h>
#include <FastLED.h>
#include <TM1637Display.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <Preferences.h>
#include <DNSServer.h>
#include "esp_camera.h"
#include "esp_http_server.h"
#include "img_converters.h"   // fmt2rgb888 (JPEG -> pixels)
#include "BoardVision.h"     // the whole detection code (was vision_server.py + grids_test.py)

const byte DNS_PORT = 53;
DNSServer dnsServer;
WebServer configServer(80);  
Preferences preferences;

bool configMode = false;

// WiFi Credentials (Wokwi)
String ssid = "Xmortian";
String password = "xdos nafis";
String pass = "1223334444";        // alias used by portal functions
String gameMode = "pva";
String difficulty = "medium";
const char* api_url = "https://chess-api.com/v1";

// ===================================================================
//  Camera (ESP32-S3 CAM N16R8). Pin map of the ESP32-S3-EYE style boards.
// ===================================================================
#define PWDN_GPIO_NUM   -1
#define RESET_GPIO_NUM  -1
#define XCLK_GPIO_NUM   15
#define SIOD_GPIO_NUM    4
#define SIOC_GPIO_NUM    5
#define Y9_GPIO_NUM     16
#define Y8_GPIO_NUM     17
#define Y7_GPIO_NUM     18
#define Y6_GPIO_NUM     12
#define Y5_GPIO_NUM     10
#define Y4_GPIO_NUM      8
#define Y3_GPIO_NUM      9
#define Y2_GPIO_NUM     11
#define VSYNC_GPIO_NUM   6
#define HREF_GPIO_NUM    7
#define PCLK_GPIO_NUM   13

// LCD I2C pins (moved away from the camera pins 8/9)
#define LCD_SDA 1
#define LCD_SCL 48

// Live view AND scans use the same fixed size, so exposure stays stable and /capture answers instantly
// XGA keeps the on-board processing fast and needs ~5 MB of the 8 MB PSRAM (your resize test: XGA = full-res results).
// For FRAMESIZE_SXGA set CAP_W 1280 / CAP_H 1024 (needs ~7 MB PSRAM - tight).
#define CAP_FRAMESIZE FRAMESIZE_XGA
#define CAP_W         1024
#define CAP_H         768
#define CAP_QUALITY   10               // lower number = better quality

httpd_handle_t web_httpd = NULL;
httpd_handle_t stream_httpd = NULL;
SemaphoreHandle_t camMutex = NULL;
bool cameraReady = false;

// On-board vision (BoardVision.cpp). These are the options vision_server.py had on its command line.
#define CV_MODE        bv::MODE_CLASSIC  // bv::MODE_COLOR = pieces painted a colour the board never has + black pieces
#define CV_ROTATE      0                 // 0 / 90 / 180 / 270   (--rotate)
#define CV_FLIP_FILES  false             // --flip-files  (board read left/right reversed)
#define CV_FLIP_RANKS  false             // --flip-ranks  (board read upside down)
#define CV_TRIES       4                 // photos tried before giving up (hand / motion / board hidden)
#define CV_DUAL_CORE   true              // frame A is processed on core 0 while core 1 handles frame B (falls back by itself if PSRAM is short)
SemaphoreHandle_t scanMutex = NULL;      // one scan at a time; also guards the /scanview picture
const unsigned long HOLD_MS = 800;       // button held this long = "show hints" (shorter = tap)
char scanCol[8][8];                      // colour the last photo showed per square: 'w', 'b', or 0 = not known
bool simOcc[8][8];                       // WOKWI_TEST_MODE: occupancy typed in over Serial instead of a photo

static const char INDEX_HTML[] =
  "<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>ESP32-S3 Cam</title>"
  "<style>body{font-family:sans-serif;background:#111;color:#eee;text-align:center}"
  "img{max-width:100%;border:2px solid #444;margin-top:12px}"
  "a{color:#6cf;margin:0 12px}</style></head><body>"
  "<h2>SkyeKnet Board Camera</h2>"
  "<img id='s'><br>"
  "<p><a href='/capture' target='_blank'>Photo (view)</a>"
  "<a href='/download'>Photo (download)</a>"
  "<a href='/scanview' target='_blank'>Last scan (what the board saw)</a></p>"
  "<script>document.getElementById('s').src='http://'+location.hostname+':81/stream';</script>"
  "</body></html>";

static esp_err_t index_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
}

// Shared by /capture (view in browser) and /download (save as file). No camera mode switching -> fast.
static esp_err_t photo_handler(httpd_req_t *req) {
  bool download = (req->user_ctx != NULL);
  if (xSemaphoreTake(camMutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera busy");
    return ESP_FAIL;
  }
  camera_fb_t *fb = esp_camera_fb_get();     // throw one away: it may predate the request
  if (fb) esp_camera_fb_return(fb);
  fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Photo capture FAILED");
    xSemaphoreGive(camMutex);
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  char hdr[80];
  snprintf(hdr, sizeof(hdr), "%s; filename=photo_%lu.jpg",
           download ? "attachment" : "inline", (unsigned long)millis());
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", hdr);
  esp_err_t res = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  Serial.printf("Photo: %ux%u, %u bytes, send=%d\n", fb->width, fb->height, fb->len, (int)res);
  esp_camera_fb_return(fb);
  xSemaphoreGive(camMutex);
  return res;
}

// Last scan as a picture: the flat 800x800 board, red = piece, green = empty, yellow = unsure (24-bit BMP, no encoder needed)
static esp_err_t scanview_handler(httpd_req_t *req) {
  if (scanMutex == NULL || xSemaphoreTake(scanMutex, pdMS_TO_TICKS(3000)) != pdTRUE) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan running");
    return ESP_FAIL;
  }
  int w = 0, h = 0;
  const uint8_t *img = bv::debugImage(&w, &h);
  if (!img) {
    xSemaphoreGive(scanMutex);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "no scan yet");
    return ESP_FAIL;
  }
  uint32_t rowBytes = (uint32_t)w * 3, imgBytes = rowBytes * h, fileBytes = 54 + imgBytes;   // 800*3 is a multiple of 4: no padding
  uint8_t hdr[54] = {0};
  hdr[0] = 'B'; hdr[1] = 'M';
  memcpy(hdr + 2, &fileBytes, 4);
  uint32_t off = 54, dib = 40, planes = 1, bpp = 24;
  memcpy(hdr + 10, &off, 4);
  memcpy(hdr + 14, &dib, 4);
  memcpy(hdr + 18, &w, 4);
  memcpy(hdr + 22, &h, 4);
  memcpy(hdr + 26, &planes, 2);
  memcpy(hdr + 28, &bpp, 2);
  memcpy(hdr + 34, &imgBytes, 4);
  httpd_resp_set_type(req, "image/bmp");
  esp_err_t res = httpd_resp_send_chunk(req, (const char *)hdr, 54);
  for (int y = h - 1; y >= 0 && res == ESP_OK; y--)               // BMP rows are stored bottom-up
    res = httpd_resp_send_chunk(req, (const char *)(img + (size_t)y * rowBytes), rowBytes);
  if (res == ESP_OK) res = httpd_resp_send_chunk(req, NULL, 0);
  xSemaphoreGive(scanMutex);
  return res;
}

static esp_err_t stream_handler(httpd_req_t *req) {
  esp_err_t res = httpd_resp_set_type(req, "multipart/x-mixed-replace;boundary=frame");
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  char part[64];
  while (true) {
    xSemaphoreTake(camMutex, portMAX_DELAY);
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      xSemaphoreGive(camMutex);
      res = ESP_FAIL;
      break;
    }

    size_t hlen = snprintf(part, sizeof(part),
                           "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", fb->len);
    res = httpd_resp_send_chunk(req, "--frame\r\n", 9);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, part, hlen);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, (const char *)fb->buf, fb->len);
    if (res == ESP_OK) res = httpd_resp_send_chunk(req, "\r\n", 2);

    esp_camera_fb_return(fb);
    xSemaphoreGive(camMutex);
    if (res != ESP_OK) break;   // browser closed the stream
    delay(1);                   // lets a waiting photo request grab the mutex
  }
  return res;
}

void startServers() {
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.stack_size = 8192;
  config.max_open_sockets = 4;
  config.lru_purge_enable = true;      // drop dead connections instead of hanging
  config.recv_wait_timeout = 10;
  config.send_wait_timeout = 10;

  httpd_uri_t index_uri    = { "/",         HTTP_GET, index_handler, NULL };
  httpd_uri_t capture_uri  = { "/capture",  HTTP_GET, photo_handler, NULL };
  httpd_uri_t download_uri = { "/download", HTTP_GET, photo_handler, (void *)1 };
  httpd_uri_t scanview_uri = { "/scanview", HTTP_GET, scanview_handler, NULL };
  if (httpd_start(&web_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(web_httpd, &index_uri);
    httpd_register_uri_handler(web_httpd, &capture_uri);
    httpd_register_uri_handler(web_httpd, &download_uri);
    httpd_register_uri_handler(web_httpd, &scanview_uri);
  }

  config.server_port += 1;   // 81
  config.ctrl_port   += 1;
  httpd_uri_t stream_uri = { "/stream", HTTP_GET, stream_handler, NULL };
  if (httpd_start(&stream_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(stream_httpd, &stream_uri);
  }
}

bool initCamera() {
  camMutex = xSemaphoreCreateMutex();

  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = CAP_FRAMESIZE;
  config.jpeg_quality = CAP_QUALITY;
  config.fb_count = 2;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.grab_mode = CAMERA_GRAB_LATEST;

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("CAMERA INIT FAILED: 0x%x\n", err);
    return false;
  }
  Serial.printf("PSRAM found: %d, size: %u\n", psramFound(), ESP.getPsramSize());
  Serial.printf("Free PSRAM: %u, largest block: %u\n",
                ESP.getFreePsram(), heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
  Serial.printf("Free heap: %u\n", ESP.getFreeHeap());

  sensor_t *sens = esp_camera_sensor_get();
  if (sens->id.PID == OV3660_PID) {
    sens->set_vflip(sens, 1);          // OV3660 often comes out upside down
    sens->set_brightness(sens, 1);
    sens->set_saturation(sens, -1);
  }
  sens->set_whitebal(sens, 1);         // auto white balance
  sens->set_awb_gain(sens, 1);
  sens->set_exposure_ctrl(sens, 1);    // auto exposure
  sens->set_aec2(sens, 1);             // better auto exposure algorithm
  sens->set_gain_ctrl(sens, 1);        // auto gain
  sens->set_lenc(sens, 1);             // lens shading correction
  sens->set_framesize(sens, CAP_FRAMESIZE);
  sens->set_quality(sens, CAP_QUALITY);
  Serial.println("Camera init OK");
  return true;
}

byte pawn[8] = {
  B00000, B00100, B01110, B00100, B00100, B01110, B11111, B00000
};

int halfMoveClock = 0;
int fullMoveNumber = 1;


TM1637Display display1(40, 41);   // moved (20/21 are USB / spare)
TM1637Display display2(39, 38);
LiquidCrystal_I2C lcd(0x27, 16, 2);
bool lcdPresent = false;                 // set in setup(): false = no LCD answering, so all LCD drawing is skipped

// Clock Variables
#define START_TIME_SEC 1800
int p1Time = START_TIME_SEC, p2Time = START_TIME_SEC;
bool endedOnTime = false;
bool p1Turn = true;
bool gameStarted = false;
unsigned long lastTick = 0;

// Display Update Variables
unsigned long lastDisplayUpdate = 0;
const int displayUpdateInterval = 3000;
int displayState = 0;

byte rowPatterns[8] = {
  0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80
};


// LED Colors
CRGB leds[LED_COUNT];
const CRGB PROMOTION_COLOR = CRGB(255, 215, 0);
const CRGB MOVE_COLOR = CRGB(0, 255, 0);
const CRGB CAPTURE_COLOR = CRGB(255, 0, 0);
const CRGB ORIGIN_COLOR = CRGB(100, 100, 255);
const CRGB AI_FROM_COLOR = CRGB(255, 255, 0);  // Yellow - AI wants to move from
const CRGB AI_TO_COLOR = CRGB(0, 255, 255);    // Cyan - AI wants to move to

char initialBoard[8][8] = {
  {'R', 'N', 'B', 'Q', 'K', 'B', 'N', 'R'},
  {'P', 'P', 'P', 'P', 'P', 'P', 'P', 'P'},
  {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
  {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
  {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
  {' ', ' ', ' ', ' ', ' ', ' ', ' ', ' '},
  {'p', 'p', 'p', 'p', 'p', 'p', 'p', 'p'},
  {'r', 'n', 'b', 'q', 'k', 'b', 'n', 'r'}
};

char board[8][8];

// AI Move State
String aiMoveFrom = "";
String aiMoveTo = "";
bool waitingForAIMove = false;
bool aiMoveInProgress = false;

const char* aiGreetings[] = {
  "Hello! I am SkyeKnet! Your personal ChessCare Companion.(๑>ᴗ<๑)",
  "FINALLY A WORTHY OPPONENT, OUR BATTLE WILL BE LEGENDARY.(˵•̀ᴗ•́˵)"
};

const char* aiRandomLines[] = {
  "My dream is to dethrone Stockfish someday (ง •̀_•́)ง",
  "Castle all you want! Your king is mine to take! ᕙ(⇀‸↼‶)ᕗ",
  "Sacrifice the kinggggggggggggg! ୧(๑•̀ᗝ•́)૭",
  "Let me cook! ψ(｀∇´)ψ",
  "My circuits are throbbing, THROBBING!! (ง ‵□′)ง",
  "Is that your best move? How cute. (¬‿¬)",
  "Calculated. 10,000 moves ahead... ( •̀_•́ )✧",
  "Error 404: Your defense not found. ┐(︶▽︶)┌"
};

// Game state tracking
bool whiteTurn = true;
bool gameOver = false;
char winner = ' ';

// Castling rights
bool whiteKingMoved = false;
bool whiteRookKingsideMoved = false;
bool whiteRookQueensideMoved = false;
bool blackKingMoved = false;
bool blackRookKingsideMoved = false;
bool blackRookQueensideMoved = false;

// En passant tracking
int enPassantCol = -1;
int enPassantRow = -1;

// Move history for FEN generation
String moveHistory = "";

// Function Prototypes
void fireworkAnimation();
void startGameAnimation();
void captureAnimation();
void promotionAnimation(int col);
void checkForPromotion(int targetRow, int targetCol, char piece);
void getPossibleMoves(int row, int col, int &moveCount, int moves[][2]);
int getPixelIndex(int row, int col);
void handleSerialCommands();
void showLEDPattern();
bool isSquareAttacked(int row, int col, char byColor);
bool isKingInCheck(char kingColor);
bool isCheckmate(char kingColor);
bool wouldMoveLeaveKingInCheck(int fromRow, int fromCol, int toRow, int toCol);
void updateCastlingRights(int fromRow, int fromCol, char piece);
String generateFEN();
void getAIMove();
void showAIMove();
void executeAIMove();
bool scanBoardCV(bool occ[8][8], bool unsure[8][8]);
void buildExpectedOcc(char want[8][8]);
void applyMoveToOcc(char want[8][8], int fr, int fc, int tr, int tc);
int occMismatches(bool occ[8][8], bool unsure[8][8], char want[8][8]);
int findMatchingMoves(bool occ[8][8], bool unsure[8][8], char color, int found[][4], int maxFound);
void printOccGrid(bool occ[8][8], bool unsure[8][8]);
void showBoardMismatch(bool occ[8][8], bool unsure[8][8], char want[8][8], const char* line1);
int showLegalMoveHints(int row, int col);
void commitPlayerMove(int row, int col, int targetRow, int targetCol);
int chooseCandidate(int cand[][4], int n);
void handlePlayerButton(bool isHold);
void verifyAIMoveByScan();
void startGameByButton(bool skipCheck);
void handleButtonEvent(int btn, bool isHold);
int pollButtons(bool &isHold);
void tickClock();
void updateClock();
void displayClockInfo();
void scrollCredits();
void playAIDialogue(const char* text, bool slowScroll);
void displayStaticInfo(const char* top, const char* bottom);
void printBoardSerial();
int countPieces(char color);
int calculateMaterial();
bool isStalemate(char playerColor);

int getPixelIndex(int row, int col) {
  int r = 7 - col;        // swap
  int c = row;        // swap
  int rowStart = r * LEDS_PER_ROW;

  if (r % 2 == 0) {
    if (c <= 3) {
      return rowStart + (c * 2);
    } else {
      return rowStart + 9 + ((c - 4) * 2);
    }
  } else {
    if (c >= 4) {
      return rowStart + ((7 - c) * 2);
    } else {
      return rowStart + 9 + ((3 - c) * 2);
    }
  }
}


void printBoardSerial() {
  Serial.println();
  for (int row = 7; row >= 0; row--) {
    Serial.print(row + 1);
    Serial.print(" | ");
    for (int col = 0; col < 8; col++) {
      char piece = board[row][col];
      Serial.print(piece == ' ' ? '.' : piece);
      Serial.print(" ");
    }
    Serial.println();
  }
  Serial.println("  +----------------");
  Serial.println("    a b c d e f g h");
  Serial.print("Turn: ");
  if (isAIPlaying && !whiteTurn) Serial.println("AI (black) - wait for its move, make it on the board, then type PW");
  else Serial.println(whiteTurn ? "WHITE - make your move on the board, then type PW" : "BLACK - make your move on the board, then type PB");
  Serial.println();
}


// Generate FEN string from current board state
String generateFEN() {
  String fen = "";
  
  // 1. Board position
  for (int row = 7; row >= 0; row--) {
    int emptyCount = 0;
    for (int col = 0; col < 8; col++) {
      char piece = board[row][col];
      if (piece == ' ') {
        emptyCount++;
      } else {
        if (emptyCount > 0) {
          fen += String(emptyCount);
          emptyCount = 0;
        }
        fen += piece;
      }
    }
    if (emptyCount > 0) fen += String(emptyCount);
    if (row > 0) fen += "/";
  }
  
  // 2. Active color
  fen += whiteTurn ? " w " : " b ";
  
  // 3. Castling availability
  String castling = "";
  if (!whiteKingMoved) {
    if (!whiteRookKingsideMoved) castling += "K";
    if (!whiteRookQueensideMoved) castling += "Q";
  }
  if (!blackKingMoved) {
    if (!blackRookKingsideMoved) castling += "k";
    if (!blackRookQueensideMoved) castling += "q";
  }
  if (castling == "") castling = "-";
  fen += castling;
  
// 4. En passant target square
fen += " ";
if (enPassantCol != -1 && enPassantRow != -1) {
  bool epUsable = false;
  int leftCol  = enPassantCol - 1;
  int rightCol = enPassantCol + 1;

  if (whiteTurn) {
    // Black just double-pushed a pawn — check if a WHITE pawn sits beside it
    // The black pawn that just moved is at enPassantRow+1 (one past the ep square)
    int blackPawnRow = enPassantRow + 1;
    if (leftCol  >= 0 && board[blackPawnRow][leftCol]  == 'P') epUsable = true;
    if (rightCol <  8 && board[blackPawnRow][rightCol] == 'P') epUsable = true;
  } else {
    // White just double-pushed a pawn — check if a BLACK pawn sits beside it
    // The white pawn that just moved is at enPassantRow-1
    int whitePawnRow = enPassantRow - 1;
    if (leftCol  >= 0 && board[whitePawnRow][leftCol]  == 'p') epUsable = true;
    if (rightCol <  8 && board[whitePawnRow][rightCol] == 'p') epUsable = true;
  }

  if (epUsable) {
    fen += (char)('a' + enPassantCol);
    fen += String(enPassantRow + 1);
  } else {
    fen += "-";
  }
} else {
  fen += "-";
}
  
  // 5. Halfmove clock and 6. Fullmove number
  fen += " 0 1";
  
  return fen;
}

// Engine A: chess-api.com (POST). Fills aiMoveFrom / aiMoveTo, returns true on success.
bool askChessApi(const String& fen, int depth, int timeoutMs) {
  HTTPClient http;
  http.begin(api_url);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(timeoutMs);

  StaticJsonDocument<512> requestDoc;
  requestDoc["fen"] = fen;
  requestDoc["depth"] = depth;
  requestDoc["variant"] = "standard";
  String requestBody;
  serializeJson(requestDoc, requestBody);

  bool ok = false;
  int httpResponseCode = http.POST(requestBody);

  if (httpResponseCode == 200) {
    String response = http.getString();
    Serial.println("Raw API Response: " + response);

    DynamicJsonDocument responseDoc(2048);
    DeserializationError error = deserializeJson(responseDoc, response);
    if (!error) {
      JsonObject bestMove = responseDoc.as<JsonObject>();
      if (responseDoc.is<JsonArray>()) bestMove = responseDoc[0];

      if (!bestMove.isNull() && bestMove.containsKey("from")) {
        aiMoveFrom = bestMove["from"].as<String>();
        aiMoveTo = bestMove["to"].as<String>();
        ok = true;
      } else {
        Serial.println("chess-api.com: move object not found in JSON.");
      }
    } else {
      Serial.print("JSON Parse Error: "); Serial.println(error.c_str());
    }
  } else {
    Serial.print("chess-api.com HTTP Error: "); Serial.println(httpResponseCode);
  }
  http.end();
  return ok;
}

// Engine B: stockfish.online (GET). Reply: {"success":true,"bestmove":"bestmove e7e5 ponder g1f3",...}
bool askStockfishOnline(const String& fen, int depth, int timeoutMs) {
  String f = fen;
  f.replace(" ", "%20");
  if (depth > 15) depth = 15;                       // this service caps the depth

  HTTPClient http;
  http.begin("https://stockfish.online/api/s/v2.php?fen=" + f + "&depth=" + String(depth));
  http.setTimeout(timeoutMs);

  bool ok = false;
  int httpResponseCode = http.GET();

  if (httpResponseCode == 200) {
    String response = http.getString();
    Serial.println("Raw API Response: " + response);

    int p = response.indexOf("bestmove ");
    if (p >= 0 && response.indexOf("\"success\":true") >= 0) {
      String mv = response.substring(p + 9, p + 13);   // e.g. "e7e5"
      if (mv.length() == 4 && mv != "(non") {
        aiMoveFrom = mv.substring(0, 2);
        aiMoveTo = mv.substring(2, 4);
        ok = true;
      }
    }
    if (!ok) Serial.println("stockfish.online: no usable move in the reply.");
  } else {
    Serial.print("stockfish.online HTTP Error: "); Serial.println(httpResponseCode);
  }
  http.end();
  return ok;
}

void getAIMove() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected!");
    displayStaticInfo("AI Error:", "No WiFi");
    return;
  }

  displayStaticInfo("SkyeKnet is", "Thinking...");

  // Difficulty Mapping
  int depth = (difficulty == "hard") ? 18 : (difficulty == "easy") ? 8 : 13;

  String fen = generateFEN();

  // --- ADDED FOR SERIAL MONITOR ---
  Serial.println("\n--- SkyeKnet AI Request ---");
  Serial.print("Difficulty: "); Serial.println(difficulty);
  Serial.print("Sending FEN: "); Serial.println(fen);
  // ---------------------------------

  // Try the primary engine first; if it fails, switch to the other one automatically.
  bool got = false;
  for (int round = 0; !got && round < 2; round++) {
    bool useStockfishOnline = (PRIMARY_ENGINE == 1) ? (round == 0) : (round == 1);
    const char* name = useStockfishOnline ? "stockfish.online" : "chess-api.com";

    if (round == 1) {
      Serial.println("Primary engine failed, switching to the backup engine...");
      displayStaticInfo("Switching to", "backup engine");
    }
    Serial.print("Engine "); Serial.print(round + 1); Serial.print(": "); Serial.println(name);

    got = useStockfishOnline ? askStockfishOnline(fen, depth, 15000)
                             : askChessApi(fen, depth, 15000);
  }

  if (!got) {
    Serial.println("ENGINE OFFLINE: both engines failed. Press your button (PW) to ask again.");
    displayStaticInfo("Engine Offline", "Press to retry");
    return;
  }

  // --- THIS RESTORES THE "TARGET LOCKED" LOG ---
  Serial.println("--- Move Found! ---");
  Serial.print("Target Locked: ");
  Serial.print(aiMoveFrom);
  Serial.print(" -> ");
  Serial.println(aiMoveTo);
  // ---------------------------------------------

  showAIMove();
  waitingForAIMove = true;

  if (random(0, 3) == 1) {
    playAIDialogue(aiRandomLines[random(0, 8)], false);
  }
}
void setSquareColor(int row, int col, CRGB color) {
  int idx = getPixelIndex(row, col);
  leds[idx] = color;
  leds[idx + 1] = color;
}
// Show AI's intended move on LEDs
void showAIMove() {
  if (aiMoveFrom.length() < 2 || aiMoveTo.length() < 2) return;
  
  int fromRow = aiMoveFrom[1] - '1';
  int fromCol = aiMoveFrom[0] - 'a';
  int toRow = aiMoveTo[1] - '1';
  int toCol = aiMoveTo[0] - 'a';
  
  FastLED.clear();
setSquareColor(fromRow, fromCol, AI_FROM_COLOR);
setSquareColor(toRow, toCol, AI_TO_COLOR);
  FastLED.show();
  
  char moveText[17];
  sprintf(moveText, "%s -> %s", aiMoveFrom.c_str(), aiMoveTo.c_str());
  displayStaticInfo("AI Move:", moveText);
  Serial.print("AI MOVE: "); Serial.print(aiMoveFrom); Serial.print(" -> "); Serial.print(aiMoveTo);
  Serial.println("   (make it on the board, then type PW)");
}


void showLEDPattern() {
  Serial.println("\n=== LED Display (Green=move, Red=capture, Blue=origin) ===");
  for (int row = 7; row >= 0; row--) {
    Serial.print(row + 1);
    Serial.print(" | ");
    for (int col = 0; col < 8; col++) {
      int idx = getPixelIndex(row, col);
      if (leds[idx].r > 100 && leds[idx].g < 50 && leds[idx].b < 50) {
        Serial.print("R ");
      } else if (leds[idx].g > 100 && leds[idx].r < 50 && leds[idx].b < 50) {
        Serial.print("G ");
      } else if (leds[idx].b > 100 && leds[idx].r < 150 && leds[idx].g < 150) {
        Serial.print("B ");
      } else if (leds[idx].r > 0 || leds[idx].g > 0 || leds[idx].b > 0) {
        Serial.print("* ");
      } else {
        Serial.print(". ");
      }
    }
    Serial.println();
  }
  Serial.println("  +----------------");
  Serial.println("    a b c d e f g h\n");
}
// Execute AI move on the board
void executeAIMove() {
  if (aiMoveFrom.length() < 2 || aiMoveTo.length() < 2) return;
  
  int fromRow = aiMoveFrom[1] - '1';
  int fromCol = aiMoveFrom[0] - 'a';
  int toRow = aiMoveTo[1] - '1';
  int toCol = aiMoveTo[0] - 'a';
  
  char piece = board[fromRow][fromCol];
  
  // Check for capture
  if (board[toRow][toCol] != ' ') {
    Serial.println("AI captures!");
    captureAnimation();
  }

    // Update half-move clock
  char aiPiece = board[fromRow][fromCol];
  bool aiIsCapture = (board[toRow][toCol] != ' ');
  if (aiIsCapture || aiPiece == 'p') {
    halfMoveClock = 0;
  } else {
    halfMoveClock++;
  }
  fullMoveNumber++;
  
  // En passant by the AI: the captured pawn stands beside the start square, not on the target square
  if ((piece == 'p' || piece == 'P') && fromCol != toCol && board[toRow][toCol] == ' ') {
    board[fromRow][toCol] = ' ';
    Serial.println("AI captures en passant!");
    captureAnimation();
  }

  // Move piece
  board[toRow][toCol] = piece;
  board[fromRow][fromCol] = ' ';

  // Track en passant possibility
  enPassantCol = -1;
  enPassantRow = -1;
  if ((piece == 'p' || piece == 'P') && abs(toRow - fromRow) == 2) {
    enPassantCol = fromCol;
    enPassantRow = (fromRow + toRow) / 2;
  }

  if ((piece == 'K' || piece == 'k') && abs(toCol - fromCol) == 2) {
    int rookRow = (piece == 'K') ? 0 : 7;
    if (toCol == 6) { // Kingside
      board[rookRow][5] = board[rookRow][7];
      board[rookRow][7] = ' ';
      Serial.println("AI castled kingside - rook moved h->f");
    } else { // Queenside
      board[rookRow][3] = board[rookRow][0];
      board[rookRow][0] = ' ';
      Serial.println("AI castled queenside - rook moved a->d");
    }
  }

  
  // Update castling rights
  updateCastlingRights(fromRow, fromCol, piece); 
  
  // Check for promotion
  checkForPromotion(toRow, toCol, piece);
  
  
  // Switch turns
  whiteTurn = !whiteTurn;
  p1Turn = !p1Turn;
  printBoardSerial();
  
// Check for checkmate / stalemate / 50-move rule after AI move
  if (isKingInCheck('w')) {
    if (isCheckmate('w')) {
      Serial.println("\n*** CHECKMATE! AI WINS! ***");
      gameOver = true;
      winner = 'b';
      displayStaticInfo("CHECKMATE!", "AI Wins!");
      for (int i = 0; i < 5; i++) {
        fill_solid(leds, LED_COUNT, CRGB::Purple);
        FastLED.show();
        delay(300);
        FastLED.clear();
        FastLED.show();
        delay(300);
      }
    } else {
      Serial.println("CHECK!");
      displayStaticInfo("WARNING!", "You're in Check!");
    }
  } else if (isStalemate('w')) {
    Serial.println("\n*** STALEMATE! DRAW! ***");
    gameOver = true;
    winner = ' ';
    displayStaticInfo("STALEMATE!", "It's a Draw!");
    for (int i = 0; i < 5; i++) {
      fill_solid(leds, LED_COUNT, CRGB::Yellow);
      FastLED.show(); delay(300);
      FastLED.clear(); FastLED.show(); delay(300);
    }
  } else if (halfMoveClock >= 100) {
    Serial.println("\n*** DRAW BY 50-MOVE RULE! ***");
    gameOver = true;
    winner = ' ';
    displayStaticInfo("50-MOVE RULE", "It's a Draw!");
    for (int i = 0; i < 5; i++) {
      fill_solid(leds, LED_COUNT, CRGB::Yellow);
      FastLED.show(); delay(300);
      FastLED.clear(); FastLED.show(); delay(300);
    }
  }
  
  waitingForAIMove = false;
  aiMoveInProgress = false;
  aiMoveFrom = "";
  aiMoveTo = "";
  
  FastLED.clear();
  FastLED.show();
}

// ===================================================================
//  CV board scanning - the camera replaces the reed switches.
//  The camera only takes a picture when a button is pressed:
//     TAP  = "I made my move, check the board"
//     HOLD = "I lifted a piece (hold it away from the board) - show me where it can go"
// ===================================================================

// Same clock logic as in loop(), for the places that wait for the player
void tickClock() {
  unsigned long now = millis();
  if (gameStarted && (now - lastTick >= 1000)) {
    lastTick = now;
    if (p1Turn && p1Time > 0) p1Time--;
    else if (!p1Turn && p2Time > 0) p2Time--;
    updateClock();
  }
}

// Returns the pin of the button that was pressed (BTN_P1 / BTN_P2) or 0.
// isHold = it was held for HOLD_MS or longer. Both buttons together = reset gesture, handled in loop().
int pollButtons(bool &isHold) {
  isHold = false;
  if (digitalRead(BTN_P1) != LOW && digitalRead(BTN_P2) != LOW) return 0;
  delay(40);                                          // debounce
  bool l1 = (digitalRead(BTN_P1) == LOW);
  bool l2 = (digitalRead(BTN_P2) == LOW);
  if (l1 == l2) return 0;                             // both (reset gesture) or a bounce
  int btn = l1 ? BTN_P1 : BTN_P2;
  int other = l1 ? BTN_P2 : BTN_P1;
  unsigned long t0 = millis();
  while (digitalRead(btn) == LOW) {
    if (digitalRead(other) == LOW) return 0;          // second button joined: reset gesture
    delay(10);
  }
  isHold = (millis() - t0 >= HOLD_MS);
  return btn;
}

void printOccGrid(bool occ[8][8], bool unsure[8][8]) {
  Serial.println("\n=== Camera view (# piece, . empty, ? unsure) ===");
  for (int row = 7; row >= 0; row--) {
    Serial.print(row + 1);
    Serial.print(" | ");
    for (int col = 0; col < 8; col++) {
      if (unsure[row][col]) Serial.print("? ");
      else if (!occ[row][col]) Serial.print(". ");
      else Serial.print(scanCol[row][col] == 'w' ? "W " : scanCol[row][col] == 'b' ? "B " : "# ");
    }
    Serial.println();
  }
  Serial.println("  +----------------");
  Serial.println("    a b c d e f g h\n");
}

// Which squares should hold a piece according to the game
// 0 = empty square, 'w' = white piece, 'b' = black piece. (The white pieces are the painted ones.)
void buildExpectedOcc(char want[8][8]) {
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      char p = board[r][c];
      want[r][c] = (p == ' ') ? 0 : ((p >= 'a' && p <= 'z') ? 'b' : 'w');
    }
}

// Occupancy after a move (castling also moves the rook, en passant also removes the captured pawn)
void applyMoveToOcc(char want[8][8], int fr, int fc, int tr, int tc) {
  char piece = board[fr][fc];
  char side = want[fr][fc];
  want[fr][fc] = 0;
  want[tr][tc] = side;                                 // a capture replaces the enemy side with the mover's side
  if ((piece == 'K' || piece == 'k') && abs(tc - fc) == 2) {
    int rookRow = (piece == 'K') ? 0 : 7;
    if (tc == 6) { want[rookRow][7] = 0; want[rookRow][5] = side; }
    else         { want[rookRow][0] = 0; want[rookRow][3] = side; }
  }
  if ((piece == 'P' || piece == 'p') && tc != fc && board[tr][tc] == ' ') {
    want[fr][tc] = 0;                                  // en passant: captured pawn beside the start square
  }
}

// Number of squares where the photo disagrees with `want` (squares the camera was unsure about are ignored)
// A square also disagrees when both say "piece" but the camera sees the other side's colour (scanCol[][] known).
int occMismatches(bool occ[8][8], bool unsure[8][8], char want[8][8]) {
  int n = 0;
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++) {
      if (unsure[r][c]) continue;
      if (occ[r][c] != (want[r][c] != 0)) n++;
      else if (occ[r][c] && scanCol[r][c] && scanCol[r][c] != want[r][c]) n++;
    }
  return n;
}

// Every legal move of `color` whose resulting occupancy equals the photo. found[i] = {fromRow, fromCol, toRow, toCol}
int findMatchingMoves(bool occ[8][8], bool unsure[8][8], char color, int found[][4], int maxFound) {
  int n = 0;
  char base[8][8];
  buildExpectedOcc(base);
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char p = board[r][c];
      if (p == ' ') continue;
      char pc = (p >= 'a' && p <= 'z') ? 'b' : 'w';
      if (pc != color) continue;

      int moveCount = 0;
      int moves[30][2];
      getPossibleMoves(r, c, moveCount, moves);
      for (int i = 0; i < moveCount; i++) {
        if (wouldMoveLeaveKingInCheck(r, c, moves[i][0], moves[i][1])) continue;
        char want[8][8];
        memcpy(want, base, sizeof(base));
        applyMoveToOcc(want, r, c, moves[i][0], moves[i][1]);
        if (occMismatches(occ, unsure, want) == 0 && n < maxFound) {
          found[n][0] = r; found[n][1] = c; found[n][2] = moves[i][0]; found[n][3] = moves[i][1];
          n++;
        }
      }
    }
  }
  return n;
}

// Camera timing (microseconds, summed over the frames of one scan) - printed by scanBoardCV()
static uint32_t camTFetch = 0, camTDecode = 0, camTWaitMutex = 0;
static int camFrames = 0;

// Camera frame -> pixels, the job cv2.imdecode did in vision_server.py. Same "throw one away" trick as /capture.
static bool camGrabBGR(uint8_t *bgr, int maxW, int maxH, int *w, int *h, void *) {
  uint32_t t0 = micros();
  if (xSemaphoreTake(camMutex, pdMS_TO_TICKS(3000)) != pdTRUE) return false;
  uint32_t t1 = micros();
  camera_fb_t *fb = esp_camera_fb_get();             // it may predate this request
  if (fb) esp_camera_fb_return(fb);
  fb = esp_camera_fb_get();
  uint32_t t2 = micros();
  bool ok = false;
  if (fb) {
    if (fb->format == PIXFORMAT_JPEG && (int)fb->width <= maxW && (int)fb->height <= maxH) {
      ok = fmt2rgb888(fb->buf, fb->len, fb->format, bgr);
      if (ok) { *w = fb->width; *h = fb->height; }
    }
    esp_camera_fb_return(fb);
  }
  uint32_t t3 = micros();
  xSemaphoreGive(camMutex);
  camTWaitMutex += t1 - t0;
  camTFetch += t2 - t1;
  camTDecode += t3 - t2;
  camFrames++;
  if (!ok) Serial.println("[SCAN] camera frame could not be decoded");
  return ok;
}

// Photograph the board and work out which squares are occupied - all on the ESP32 (BoardVision.cpp).
// occ / unsure are in game coordinates: [rank-1][file a..h]. Returns false (and shows why) if no usable scan.
// Prints a [TIME] report over Serial: where the time of every scan went.
bool scanBoardCV(bool occ[8][8], bool unsure[8][8]) {
  if (WOKWI_TEST_MODE) {                               // no camera: use the board typed in over Serial
    for (int r = 0; r < 8; r++)
      for (int c = 0; c < 8; c++) { occ[r][c] = simOcc[r][c]; unsure[r][c] = false; scanCol[r][c] = 0; }
    return true;
  }
  unsigned long tStart = millis();

  // The LEDs glow through the squares and would confuse the camera, so switch them off first
  FastLED.clear();
  FastLED.show();
  unsigned long tLed = millis();

  if (!cameraReady) {
    Serial.println("[SCAN] camera not working");
    displayStaticInfo("Camera failed", "check PSRAM");
    return false;
  }
  delay(250);                                          // let the camera's auto-exposure settle after the LEDs went off
  unsigned long tSettled = millis();

  if (scanMutex == NULL) scanMutex = xSemaphoreCreateMutex();
  xSemaphoreTake(scanMutex, portMAX_DELAY);
  camTFetch = camTDecode = camTWaitMutex = 0;
  camFrames = 0;
  bv::Config cfg;
  cfg.mode = CV_MODE;
  cfg.rotate = CV_ROTATE;
  cfg.flipFiles = CV_FLIP_FILES;
  cfg.flipRanks = CV_FLIP_RANKS;
  cfg.tries = CV_TRIES;
  cfg.dualCore = CV_DUAL_CORE;
  cfg.maxW = CAP_W;
  cfg.maxH = CAP_H;
  bv::Result res;
  unsigned long t0 = millis();
  bool ok = bv::scan(camGrabBGR, NULL, cfg, res);
  unsigned long tVision = millis() - t0;
  xSemaphoreGive(scanMutex);

  // ---------------- timing report ----------------
  const bv::Timing &tm = bv::lastTiming();
  auto ms = [](uint32_t us) { return us / 1000.0; };
  uint32_t grab = tm.grabA + tm.grabB;
  uint32_t find = tm.findA + tm.findB;
  uint32_t warp = tm.warpA + tm.warpB;
  Serial.println("[TIME] ============ SCAN TIMING (ms) ============");
  Serial.printf("[TIME] result            : %s   attempts: %d   heap free %u, PSRAM free %u (lowest ever %u)\n", ok ? "OK" : "FAILED", tm.attempts,
                (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(), (unsigned)ESP.getMinFreePsram());
  Serial.printf("[TIME] LEDs off          : %lu\n", tLed - tStart);
  Serial.printf("[TIME] exposure settle   : %lu   (the fixed delay(250) in this function)\n", tSettled - tLed);
  Serial.printf("[TIME] CAMERA (%d frames) : %.0f   = fetch %.0f + JPEG decode %.0f + mutex wait %.0f\n", camFrames, ms(grab), ms(camTFetch), ms(camTDecode), ms(camTWaitMutex));
  Serial.printf("[TIME] find board        : %.0f   (frame A %.0f, frame B %.0f)\n", ms(find), ms(tm.findA), ms(tm.findB));
  Serial.printf("[TIME] warp to flat      : %.0f   (A gray %.0f, B colour %.0f)\n", ms(warp), ms(tm.warpA), ms(tm.warpB));
  Serial.printf("[TIME] frame A blur      : %.0f   (dual-core only; single-core counts it in the motion check)\n", ms(tm.blurA));
  Serial.printf("[TIME] stall waiting A   : %.0f   (dual-core only: time core 1 waited for core 0)\n", ms(tm.stallA));
  Serial.printf("[TIME] motion check      : %.0f\n", ms(tm.motion));
  Serial.printf("[TIME] checker pattern   : %.0f\n", ms(tm.checker));
  Serial.printf("[TIME] hand check        : %.0f\n", ms(tm.hand));
  Serial.printf("[TIME] occupancy + side  : %.0f\n", ms(tm.occupancy));
  Serial.printf("[TIME] debug picture     : %.0f\n", ms(tm.debug));
  Serial.printf("[TIME] deliberate waits  : %.0f   (pauses after failed photos)\n", ms(tm.wait));
  Serial.println("[TIME] NOTE: in dual-core mode find/warp/blur of frame A run IN PARALLEL, so the lines above add up to more than 'vision total'.");
  Serial.printf("[TIME] vision total      : %lu   (everything inside bv::scan, camera included)\n", tVision);
  Serial.printf("[TIME] BUTTON -> RESULT  : %lu\n", millis() - tStart);
  Serial.println("[TIME] ==========================================");

  if (!ok) {
    Serial.print("[SCAN] no usable photo: "); Serial.println(res.reason);
    displayStaticInfo("Scan failed", res.shortReason);
    return false;
  }
  for (int i = 0; i < 64; i++) {
    occ[i / 8][i % 8] = (res.occ[i] == '1');
    unsure[i / 8][i % 8] = (res.unsure[i] == '1');
    char k = res.col[i];
    scanCol[i / 8][i % 8] = (k == 'W') ? 'w' : (k == 'B') ? 'b' : 0;
  }
  printOccGrid(occ, unsure);
  return true;
}

// Light up (red) every square where the camera disagrees with the game, so the player can fix it
void showBoardMismatch(bool occ[8][8], bool unsure[8][8], char want[8][8], const char* line1) {
  bool bad[8][8];
  int n = 0;
  Serial.println("Camera and game disagree on:");
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      bool wrongColour = occ[r][c] && want[r][c] && scanCol[r][c] && scanCol[r][c] != want[r][c];
      bad[r][c] = (!unsure[r][c] && (occ[r][c] != (want[r][c] != 0) || wrongColour));
      if (bad[r][c]) {
        n++;
        Serial.print("  ");
        Serial.print((char)('a' + c));
        Serial.print(r + 1);
        Serial.println(wrongColour ? " - wrong colour piece" : (want[r][c] ? " - piece missing" : " - unexpected piece"));
      }
    }
  }
  char line2[17];
  snprintf(line2, sizeof(line2), "%d square%s off", n, n == 1 ? "" : "s");
  displayStaticInfo(line1, line2);

  for (int blink = 0; blink < 4; blink++) {
    FastLED.clear();
    if (blink % 2 == 0) {
      for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
          if (bad[r][c]) setSquareColor(r, c, CAPTURE_COLOR);
    }
    FastLED.show();
    delay(250);
  }
  FastLED.clear();                                     // leave them lit until the next scan
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++)
      if (bad[r][c]) setSquareColor(r, c, CAPTURE_COLOR);
  FastLED.show();
}

// Show where the piece on (row, col) may go: blue = piece, green = move, red = capture. Returns the number of moves.
int showLegalMoveHints(int row, int col) {
  int moveCount = 0;
  int moves[30][2];
  getPossibleMoves(row, col, moveCount, moves);

  int legalMoveCount = 0;
  int legalMoves[30][2];
  for (int i = 0; i < moveCount; i++) {
    if (!wouldMoveLeaveKingInCheck(row, col, moves[i][0], moves[i][1])) {
      legalMoves[legalMoveCount][0] = moves[i][0];
      legalMoves[legalMoveCount][1] = moves[i][1];
      legalMoveCount++;
    }
  }

  Serial.print("Possible moves: ");
  Serial.println(legalMoveCount);
  if (legalMoveCount == 0) {
    Serial.println("No legal moves for this piece.");
    FastLED.clear();
    FastLED.show();
    return 0;
  }

  FastLED.clear();
  setSquareColor(row, col, ORIGIN_COLOR);
  for (int i = 0; i < legalMoveCount; i++) {
    int r = legalMoves[i][0];
    int c = legalMoves[i][1];
    setSquareColor(r, c, (board[r][c] == ' ') ? MOVE_COLOR : CAPTURE_COLOR);

    Serial.print("  -> ");
    Serial.print((char)('a' + c));
    Serial.print(r + 1);
    Serial.println((board[r][c] == ' ') ? " (move)" : " (CAPTURE)");
  }
  FastLED.show();

  if (WOKWI_TEST_MODE) showLEDPattern();
  return legalMoveCount;
}

// The move has been seen and checked: update the game (this is the old "Move confirmed! Executing..." part)
void commitPlayerMove(int row, int col, int targetRow, int targetCol) {
  char piece = board[row][col];
  Serial.println("Move confirmed! Executing...");

  bool isCapture = (board[targetRow][targetCol] != ' ');
  if (isCapture) {
    Serial.print("CAPTURE! ");
    Serial.print(piece);
    Serial.print(" takes ");
    Serial.println(board[targetRow][targetCol]);
    captureAnimation();
  }

  // Handle castling
  if ((piece == 'K' || piece == 'k') && abs(targetCol - col) == 2) {
    Serial.println("CASTLING!");
    int rookRow = (piece == 'K') ? 0 : 7;
    if (targetCol == 6) {
      board[rookRow][5] = board[rookRow][7];
      board[rookRow][7] = ' ';
      Serial.println("Kingside castling - rook moved h to f");
    } else {
      board[rookRow][3] = board[rookRow][0];
      board[rookRow][0] = ' ';
      Serial.println("Queenside castling - rook moved a to d");
    }
  }

  // Handle en passant
  if ((piece == 'P' || piece == 'p') && targetCol != col && board[targetRow][targetCol] == ' ') {
    int captureRow = (piece == 'P') ? targetRow - 1 : targetRow + 1;
    Serial.print("EN PASSANT! Captured pawn at ");
    Serial.print((char)('a' + targetCol));
    Serial.println(captureRow + 1);
    board[captureRow][targetCol] = ' ';
    captureAnimation();
  }

  // Update board
  board[targetRow][targetCol] = piece;
  board[row][col] = ' ';

  // Track en passant possibility
  enPassantCol = -1;
  enPassantRow = -1;
  if ((piece == 'P' || piece == 'p') && abs(targetRow - row) == 2) {
    enPassantCol = col;
    enPassantRow = (row + targetRow) / 2;
  }

  updateCastlingRights(row, col, piece);
  checkForPromotion(targetRow, targetCol, piece);

  whiteTurn = !whiteTurn;
  if (gameStarted) p1Turn = !p1Turn;
  printBoardSerial();

  // Update half-move clock (reset on capture or pawn move, else increment)
  if (isCapture || piece == 'P' || piece == 'p') {
    halfMoveClock = 0;
  } else {
    halfMoveClock++;
  }
  if (!whiteTurn) fullMoveNumber++; // increments after Black moves

  // Check for check / checkmate / stalemate / 50-move rule
  char enemyColor = whiteTurn ? 'w' : 'b';
  if (isKingInCheck(enemyColor)) {
    if (isCheckmate(enemyColor)) {
      Serial.println("\n*** CHECKMATE! ***");
      gameOver = true;
      winner = (enemyColor == 'w') ? 'b' : 'w';

      if (isAIPlaying) {
        displayStaticInfo("CHECKMATE!", winner == 'w' ? "You Win!" : "AI Wins!");
      } else {
        displayStaticInfo("CHECKMATE!", winner == 'w' ? "White Wins!" : "Black Wins!");
      }

      for (int i = 0; i < 5; i++) {
        fill_solid(leds, LED_COUNT, (winner == 'w') ? CRGB::White : CRGB::Purple);
        FastLED.show(); delay(300);
        FastLED.clear(); FastLED.show(); delay(300);
      }
    } else {
      Serial.println("CHECK!");
      displayStaticInfo("CHECK!", enemyColor == 'w' ? "You're in Check!" : "AI in Check!");
    }
  } else if (isStalemate(enemyColor)) {
    Serial.println("\n*** STALEMATE! DRAW! ***");
    gameOver = true;
    winner = ' ';
    displayStaticInfo("STALEMATE!", "It's a Draw!");
    for (int i = 0; i < 5; i++) {
      fill_solid(leds, LED_COUNT, CRGB::Yellow);
      FastLED.show(); delay(300);
      FastLED.clear(); FastLED.show(); delay(300);
    }
  } else if (halfMoveClock >= 100) {
    Serial.println("\n*** DRAW BY 50-MOVE RULE! ***");
    gameOver = true;
    winner = ' ';
    displayStaticInfo("50-MOVE RULE", "It's a Draw!");
    for (int i = 0; i < 5; i++) {
      fill_solid(leds, LED_COUNT, CRGB::Yellow);
      FastLED.show(); delay(300);
      FastLED.clear(); FastLED.show(); delay(300);
    }
  }

  FastLED.clear();
  FastLED.show();

  if (!gameOver) {
    if (isAIPlaying) {
      Serial.println("Your move complete. AI is thinking...");
      displayStaticInfo("AI Thinking...", "Please wait");
      getAIMove();
    } else {
      Serial.print(whiteTurn ? "WHITE" : "BLACK");
      Serial.println("'s turn to move.");
      displayStaticInfo(whiteTurn ? "WHITE's Turn" : "BLACK's Turn", "Make your move");
    }
  }
}

// Several moves would give the same photo (e.g. one piece that can capture two different enemy pieces).
// Light each candidate in turn: tap = yes, hold = next. Returns the chosen index, or -1 if none was accepted.
int chooseCandidate(int cand[][4], int n) {
  int myBtn = (!isAIPlaying && !whiteTurn) ? BTN_P2 : BTN_P1;
  for (int i = 0; i < n; i++) {
    FastLED.clear();
    setSquareColor(cand[i][0], cand[i][1], ORIGIN_COLOR);
    setSquareColor(cand[i][2], cand[i][3], CAPTURE_COLOR);
    FastLED.show();
    char line2[17];
    snprintf(line2, sizeof(line2), "%c%d%c%d? tap=yes", 'a' + cand[i][1], cand[i][0] + 1, 'a' + cand[i][3], cand[i][2] + 1);
    displayStaticInfo("Which move?", line2);
    Serial.print("Which move? ");
    Serial.println(line2);

    bool isHold = false;
    int b = 0;
    while (b != myBtn) {
      b = pollButtons(isHold);
      tickClock();
      delay(10);
    }
    if (!isHold) return i;
  }
  return -1;
}

// A button was pressed during a human turn: look at the board.
void handlePlayerButton(bool isHold) {
  char color = whiteTurn ? 'w' : 'b';
  displayStaticInfo(isHold ? "Hint scan..." : "Checking move...", "Hold still");

  bool occ[8][8], unsure[8][8];
  if (!scanBoardCV(occ, unsure)) return;

  char base[8][8];
  buildExpectedOcc(base);

  // How does the photo differ from the position the game knows?
  // "appeared" = a piece stands where there was none, OR where the other side's piece was (a capture).
  int missing = 0, appeared = 0, missRow = -1, missCol = -1, appRow = -1, appCol = -1;
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      if (unsure[r][c]) continue;
      if (base[r][c] && !occ[r][c]) { missing++; missRow = r; missCol = c; }
      else if (!base[r][c] && occ[r][c]) { appeared++; appRow = r; appCol = c; }
      else if (base[r][c] && occ[r][c] && scanCol[r][c] && scanCol[r][c] != base[r][c]) { appeared++; appRow = r; appCol = c; }
    }
  }

  if (missing == 0 && appeared == 0) {                 // nothing changed
    FastLED.clear();
    FastLED.show();
    if (isHold) {
      Serial.println("No piece lifted.");
      displayStaticInfo("Nothing lifted", "Lift a piece");
    } else {
      Serial.println("Board unchanged - no move made.");
      displayStaticInfo("No move found", "Move, then tap");
    }
    return;
  }

  // ---------- HOLD: show hints for the one piece that is off the board
  if (isHold) {
    if (missing == 1 && appeared == 0) {
      char p = board[missRow][missCol];
      char pc = (p >= 'a' && p <= 'z') ? 'b' : 'w';
      Serial.print("Piece lifted from ");
      Serial.print((char)('a' + missCol));
      Serial.println(missRow + 1);
      Serial.print("Piece type: ");
      Serial.println(p);
      if (pc != color) {
        displayStaticInfo("Not your piece", "Put it back");
        return;
      }
      if (showLegalMoveHints(missRow, missCol) > 0) displayStaticInfo("Place it, then", "tap to confirm");
      else displayStaticInfo("No legal moves", "Put it back");
      return;
    }
    showBoardMismatch(occ, unsure, base, "Lift ONE piece");
    return;
  }

  // ---------- TAP: find the legal move that matches the photo
  int cand[8][4];
  int n = findMatchingMoves(occ, unsure, color, cand, 8);
  int pick = -1;
  if (n == 1) {
    pick = 0;
  } else if (n > 1) {
    Serial.println("More than one move gives this photo - asking the player.");
    pick = chooseCandidate(cand, n);
    if (pick < 0) {
      FastLED.clear();
      FastLED.show();
      displayStaticInfo("Move cancelled", "Tap again");
      return;
    }
  }
  if (pick >= 0) {
    Serial.print("Move seen: ");
    Serial.print((char)('a' + cand[pick][1])); Serial.print(cand[pick][0] + 1);
    Serial.print(" -> ");
    Serial.print((char)('a' + cand[pick][3])); Serial.println(cand[pick][2] + 1);
    commitPlayerMove(cand[pick][0], cand[pick][1], cand[pick][2], cand[pick][3]);
    return;
  }

  // ---------- no legal move matches
  if (missing == 1 && appeared == 1) {                 // looks like a normal move, but it is not allowed
    char p = board[missRow][missCol];
    char pc = (p >= 'a' && p <= 'z') ? 'b' : 'w';
    FastLED.clear();
    setSquareColor(missRow, missCol, CAPTURE_COLOR);
    setSquareColor(appRow, appCol, CAPTURE_COLOR);
    FastLED.show();
    if (pc != color) {
      Serial.println("That's not your piece!");
      displayStaticInfo("Not your piece", "Put it back");
    } else if ((p == 'K' || p == 'k') && appRow == missRow && abs(appCol - missCol) == 2) {
      Serial.println("Castling: move the rook too, then tap.");
      displayStaticInfo("Castling: move", "rook too, tap");
    } else {
      Serial.println("Illegal move! Put the piece back.");
      displayStaticInfo("Illegal move!", "Put piece back");
    }
    return;
  }
  showBoardMismatch(occ, unsure, base, "Board mismatch");
}

// The AI's move is on the LEDs; the player made it on the board and pressed the button.
void verifyAIMoveByScan() {
  int fromRow = aiMoveFrom[1] - '1';
  int fromCol = aiMoveFrom[0] - 'a';
  int toRow   = aiMoveTo[1]   - '1';
  int toCol   = aiMoveTo[0]   - 'a';

  displayStaticInfo("Checking AI move", "Hold still");
  bool occ[8][8], unsure[8][8];
  if (!scanBoardCV(occ, unsure)) { showAIMove(); return; }

  char base[8][8], after[8][8];
  buildExpectedOcc(base);
  memcpy(after, base, sizeof(base));
  applyMoveToOcc(after, fromRow, fromCol, toRow, toCol);

  if (occMismatches(occ, unsure, after) == 0) {
    Serial.println("AI move executed correctly!");
    executeAIMove();
    if (!gameOver) Serial.println("Your turn!");
    return;
  }
  if (occMismatches(occ, unsure, base) == 0) {         // nothing moved yet
    Serial.println("The AI move has not been made yet.");
    displayStaticInfo("Make AI move,", "then press btn");
    showAIMove();
    displayStaticInfo("Make AI move,", "then press btn");
    return;
  }

  Serial.print("WRONG MOVE! Expected: ");
  Serial.print((char)('a' + fromCol)); Serial.print(fromRow + 1);
  Serial.print(" -> ");
  Serial.print((char)('a' + toCol)); Serial.println(toRow + 1);

  char expectedMove[17];
  sprintf(expectedMove, "%c%d -> %c%d",
    ('a' + fromCol), (fromRow + 1),
    ('a' + toCol),   (toRow + 1));
  displayStaticInfo("WRONG MOVE!", expectedMove);

  for (int flash = 0; flash < 4; flash++) {
    fill_solid(leds, LED_COUNT, CRGB::Red);
    FastLED.show();
    delay(250);
    FastLED.clear();
    FastLED.show();
    delay(250);
  }

  // Fix the board, then press the button again. Show the AI move again.
  showAIMove();
  displayStaticInfo("WRONG MOVE!", expectedMove);
}

// First button press of a game: check that all pieces stand in the starting position, then start the clock.
// Holding the button starts the game without the check.
void startGameByButton(bool skipCheck) {
  if (!skipCheck) {
    displayStaticInfo("Checking board", "Hold still");
    bool occ[8][8], unsure[8][8];
    if (!scanBoardCV(occ, unsure)) return;
    char want[8][8];
    buildExpectedOcc(want);
    if (occMismatches(occ, unsure, want) != 0) {
      Serial.println("Pieces are not in the starting position.");
      showBoardMismatch(occ, unsure, want, "Set up the board");
      return;
    }
  }
  gameStarted = true;
  lastTick = millis();
  p1Turn = whiteTurn;
  Serial.println("Game clock started!");
  displayStaticInfo("GAME START!", "Good Luck!");
  startGameAnimation();
  delay(500);
}

// All button presses end up here (from loop(), or simulated with PW / PB over Serial)
void handleButtonEvent(int btn, bool isHold) {
  if (gameOver) return;

  if (!gameStarted) {
    startGameByButton(isHold);
    return;
  }

  if (p1Time == 0 || p2Time == 0) {
    gameOver = true;
    endedOnTime = true;
    winner = (p1Time == 0) ? 'b' : 'w';
    Serial.print("*** TIME UP! ");
    Serial.print(winner == 'w' ? "White" : "Black");
    Serial.println(" wins on time. (Type TIME 30 to add clock time and carry on.) ***");
    return;
  }

  if (isAIPlaying && !whiteTurn) {                     // the AI's move is on the LEDs
    if (!waitingForAIMove) { getAIMove(); return; }    // the AI request failed earlier: try again
    if (btn == BTN_P1) verifyAIMoveByScan();
    return;
  }

  int myBtn = (!isAIPlaying && !whiteTurn) ? BTN_P2 : BTN_P1;
  if (btn != myBtn) {
    Serial.println("Not your button!");
    displayStaticInfo("Not your turn", whiteTurn ? "White moves" : "Black moves");
    return;
  }
  handlePlayerButton(isHold);
}

bool isSquareAttacked(int row, int col, char byColor) {
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char piece = board[r][c];
      if (piece == ' ') continue;
      
      char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
      if (pieceColor != byColor) continue;
      
      char pieceType = (piece >= 'a' && piece <= 'z') ? piece - 32 : piece;
      
      switch(pieceType) {
        case 'P': {
          int direction = (pieceColor == 'w') ? 1 : -1;
          int captureColumns[] = {c-1, c+1};
          for (int i = 0; i < 2; i++) {
            if (r + direction == row && captureColumns[i] == col) {
              return true;
            }
          }
          break;
        }
        case 'N': {
          int knightMoves[8][2] = {{2,1}, {1,2}, {-1,2}, {-2,1},
                                    {-2,-1}, {-1,-2}, {1,-2}, {2,-1}};
          for (int i = 0; i < 8; i++) {
            if (r + knightMoves[i][0] == row && c + knightMoves[i][1] == col) {
              return true;
            }
          }
          break;
        }
        case 'K': {
          int kingMoves[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1},
                                  {1,1}, {1,-1}, {-1,1}, {-1,-1}};
          for (int i = 0; i < 8; i++) {
            if (r + kingMoves[i][0] == row && c + kingMoves[i][1] == col) {
              return true;
            }
          }
          break;
        }
        case 'R': {
          int directions[4][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}};
          for (int d = 0; d < 4; d++) {
            for (int step = 1; step < 8; step++) {
              int newRow = r + step * directions[d][0];
              int newCol = c + step * directions[d][1];
              if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
              if (newRow == row && newCol == col) return true;
              if (board[newRow][newCol] != ' ') break;
            }
          }
          break;
        }
        case 'B': {
          int directions[4][2] = {{1,1}, {1,-1}, {-1,1}, {-1,-1}};
          for (int d = 0; d < 4; d++) {
            for (int step = 1; step < 8; step++) {
              int newRow = r + step * directions[d][0];
              int newCol = c + step * directions[d][1];
              if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
              if (newRow == row && newCol == col) return true;
              if (board[newRow][newCol] != ' ') break;
            }
          }
          break;
        }
        case 'Q': {
          int directions[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}, 
                                   {1,1}, {1,-1}, {-1,1}, {-1,-1}};
          for (int d = 0; d < 8; d++) {
            for (int step = 1; step < 8; step++) {
              int newRow = r + step * directions[d][0];
              int newCol = c + step * directions[d][1];
              if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
              if (newRow == row && newCol == col) return true;
              if (board[newRow][newCol] != ' ') break;
            }
          }
          break;
        }
      }
    }
  }
  return false;
}

bool isKingInCheck(char kingColor) {
  int kingRow = -1, kingCol = -1;
  char kingPiece = (kingColor == 'w') ? 'K' : 'k';
  
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      if (board[r][c] == kingPiece) {
        kingRow = r;
        kingCol = c;
        break;
      }
    }
    if (kingRow != -1) break;
  }
  
  if (kingRow == -1) return false;
  
  char enemyColor = (kingColor == 'w') ? 'b' : 'w';
  return isSquareAttacked(kingRow, kingCol, enemyColor);
}

bool wouldMoveLeaveKingInCheck(int fromRow, int fromCol, int toRow, int toCol) {
  char piece = board[fromRow][fromCol];
  char capturedPiece = board[toRow][toCol];

  // Simulate the move
  board[toRow][toCol] = piece;
  board[fromRow][fromCol] = ' ';

  // Handle en passant: also remove the captured pawn
  int epCaptureRow = -1;
  char epCapturedPawn = ' ';
  if ((piece == 'P' || piece == 'p') && toCol != fromCol && capturedPiece == ' ') {
    // Diagonal pawn move to an empty square = en passant
    epCaptureRow = (piece == 'P') ? toRow - 1 : toRow + 1;
    epCapturedPawn = board[epCaptureRow][toCol];
    board[epCaptureRow][toCol] = ' ';
  }

  char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
  bool inCheck = isKingInCheck(pieceColor);

  // Undo the move
  board[fromRow][fromCol] = piece;
  board[toRow][toCol] = capturedPiece;
  if (epCaptureRow != -1) {
    board[epCaptureRow][toCol] = epCapturedPawn;  // restore captured pawn
  }

  return inCheck;
}
bool isCheckmate(char kingColor) {
  if (!isKingInCheck(kingColor)) return false;
  
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char piece = board[r][c];
      if (piece == ' ') continue;
      
      char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
      if (pieceColor != kingColor) continue;
      
      int moveCount = 0;
      int moves[30][2];
      getPossibleMoves(r, c, moveCount, moves);
      
      for (int i = 0; i < moveCount; i++) {
        if (!wouldMoveLeaveKingInCheck(r, c, moves[i][0], moves[i][1])) {
          return false;
        }
      }
    }
  }
  
  return true;
}

bool isStalemate(char playerColor) {
  if (isKingInCheck(playerColor)) return false;
  
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char piece = board[r][c];
      if (piece == ' ') continue;
      char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
      if (pieceColor != playerColor) continue;
      
      int moveCount = 0;
      int moves[30][2];
      getPossibleMoves(r, c, moveCount, moves);
      
      for (int i = 0; i < moveCount; i++) {
        if (!wouldMoveLeaveKingInCheck(r, c, moves[i][0], moves[i][1])) {
          return false;
        }
      }
    }
  }
  return true;
}


void updateCastlingRights(int fromRow, int fromCol, char piece) {
  if (piece == 'K') whiteKingMoved = true;
  if (piece == 'k') blackKingMoved = true;

  if (piece == 'R' && fromRow == 0 && fromCol == 0) whiteRookQueensideMoved = true;
  if (piece == 'R' && fromRow == 0 && fromCol == 7) whiteRookKingsideMoved = true;
  if (piece == 'r' && fromRow == 7 && fromCol == 0) blackRookQueensideMoved = true;
  if (piece == 'r' && fromRow == 7 && fromCol == 7) blackRookKingsideMoved = true;
}

void handleSerialCommands() {
  if (Serial.available() > 0) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    cmd.toUpperCase();

    if (cmd.startsWith("LIFT ") || cmd.startsWith("PLACE ") || cmd.startsWith("MOVE ")) {
      if (!WOKWI_TEST_MODE) {
        Serial.println("LIFT / PLACE / MOVE only work when WOKWI_TEST_MODE is true (they fake the camera).");
        return;
      }
    }

    if (cmd.startsWith("LIFT ")) {
      String square = cmd.substring(5);
      square.trim();
      square.toLowerCase();
      int col = square.charAt(0) - 'a';
      int row = square.charAt(1) - '1';

      if (row >= 0 && row < 8 && col >= 0 && col < 8) {
        Serial.print("Lifting piece from ");
        Serial.println(square);
        simOcc[row][col] = false;
      }
    }
    else if (cmd.startsWith("PLACE ")) {
      String square = cmd.substring(6);
      square.trim();
      square.toLowerCase();
      int col = square.charAt(0) - 'a';
      int row = square.charAt(1) - '1';

      if (row >= 0 && row < 8 && col >= 0 && col < 8) {
        Serial.print("Placing piece on ");
        Serial.println(square);
        simOcc[row][col] = true;
      }
    }
    else if (cmd.startsWith("MOVE ")) {
      int firstSpace = cmd.indexOf(' ');
      int secondSpace = cmd.indexOf(' ', firstSpace + 1);
      if (secondSpace < 0) return;

      String from = cmd.substring(firstSpace + 1, secondSpace);
      String to = cmd.substring(secondSpace + 1);

      from.trim();
      to.trim();
      from.toLowerCase();
      to.toLowerCase();

      if (from.length() >= 2 && to.length() >= 2) {
        int fromCol = from.charAt(0) - 'a';
        int fromRow = from.charAt(1) - '1';
        int toCol = to.charAt(0) - 'a';
        int toRow = to.charAt(1) - '1';

        if (fromRow >= 0 && fromRow < 8 && fromCol >= 0 && fromCol < 8 &&
            toRow >= 0 && toRow < 8 && toCol >= 0 && toCol < 8) {
          Serial.print("Moving piece: ");
          Serial.print(from);
          Serial.print(" -> ");
          Serial.println(to);
          simOcc[fromRow][fromCol] = false;
          simOcc[toRow][toCol] = true;
        }
      }
    }
    else if (cmd == "BOARD") {
      Serial.println("\n=== Current Board State ===");
      for (int row = 7; row >= 0; row--) {
        Serial.print(row + 1);
        Serial.print(" | ");
        for (int col = 0; col < 8; col++) {
          char piece = board[row][col];
          Serial.print(piece == ' ' ? '.' : piece);
          Serial.print(" ");
        }
        Serial.println();
      }
      Serial.println("  +----------------");
      Serial.println("    a b c d e f g h");
      Serial.print("Turn: ");
      Serial.println(whiteTurn ? "WHITE" : "BLACK");
      Serial.println();
    }
    else if (cmd == "FEN") {
      String fen = generateFEN();
      Serial.println("FEN: " + fen);

      Serial.println("\n=== Board State ===");
      for (int row = 7; row >= 0; row--) {
        Serial.print(row + 1);
        Serial.print(" | ");
        for (int col = 0; col < 8; col++) {
          char piece = board[row][col];
          Serial.print(piece == ' ' ? '.' : piece);
          Serial.print(" ");
        }
        Serial.println();
      }
      Serial.println("  +----------------");
      Serial.println("    a b c d e f g h\n");
    }
    else if (cmd == "AI") {
      getAIMove();
    }
    else if (cmd == "SCAN") {                          // take a picture and print what the camera sees
      bool occ[8][8], unsure[8][8];
      if (scanBoardCV(occ, unsure)) printOccGrid(occ, unsure);
    }
    else if (cmd == "PW") {                            // tap White's button
      handleButtonEvent(BTN_P1, false);
    }
    else if (cmd == "PWH") {                           // hold White's button
      handleButtonEvent(BTN_P1, true);
    }
    else if (cmd == "PB") {
      handleButtonEvent(BTN_P2, false);
    }
    else if (cmd == "PBH") {
      handleButtonEvent(BTN_P2, true);
    }

    else if (cmd.startsWith("TIME ")) {
      int m = cmd.substring(5).toInt();
      if (m > 0 && m <= 180) {
        p1Time = p2Time = m * 60;
        if (endedOnTime) { gameOver = false; endedOnTime = false; winner = ' '; }
        updateClock();
        Serial.print("Clocks set to "); Serial.print(m); Serial.println(" minutes each.");
      } else Serial.println("Use TIME <1-180>  (minutes)");
    }
    else if (cmd == "PORTAL") {
      preferences.begin("chess-cfg", false);
      preferences.remove("ssid");
      preferences.remove("pass");
      preferences.end();
      ssid = "";
      password = "";
      Serial.println("WiFi credentials wiped. Restarting into config portal...");
      delay(500);
      ESP.restart();
    }
    else if (cmd == "HELP") {
      Serial.println("\n=== Test Commands ===");
      Serial.println("PW / PB      - Tap White's / Black's button (check my move)");
      Serial.println("PWH / PBH    - Hold White's / Black's button (show hints)");
      Serial.println("SCAN         - Take a photo and print what the camera sees");
      Serial.println("BOARD        - Show current board");
      Serial.println("FEN          - Show FEN");
      Serial.println("AI           - Ask the AI for a move");
      Serial.println("LEDS / ANIM / FIRE - LED tests");
      Serial.println("Portal       - Open wifi Portal");
      Serial.println("LIFT e2, PLACE e4, MOVE e2 e4 - fake the camera (WOKWI_TEST_MODE only)");
      Serial.println("HELP         - Show this help");
      Serial.println("===========================\n");
    }
    else if (cmd == "FIRE") {
      Serial.println("Playing firework animation...");
      fireworkAnimation();
    }
    else if (cmd == "ANIM") {
      Serial.println("Playing start game animation...");
      startGameAnimation();
    }
  }
}
// HTML with Background Saving + Test Button
const char* htmlPage = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>SkyeKnet Setup</title>
    <style>
        body { background: #121212; color: white; font-family: sans-serif; text-align: center; padding: 20px; }
        .card { background: #1e1e1e; padding: 20px; border-radius: 15px; max-width: 350px; margin: auto; box-shadow: 0 10px 20px rgba(0,0,0,0.5); }
        .segment { margin-bottom: 20px; padding: 10px; border-top: 1px solid #333; text-align: left; }
        .label { color: #00ff88; font-size: 0.8rem; font-weight: bold; text-transform: uppercase; }
        input, select, button { width: 100%; padding: 12px; margin: 8px 0; border-radius: 5px; border: none; box-sizing: border-box; font-size: 16px; }
        button { background: #00ff88; font-weight: bold; cursor: pointer; color: black; }
        .game-btn { background: #00d4ff; }
        .restart-btn { background: #ff4444; margin-top: 10px; color: white; }
        .status { font-size: 0.9rem; margin-top: 8px; padding: 6px; border-radius: 4px; }
        .ok  { background: #1a3a1a; color: #00ff88; }
        .err { background: #3a1a1a; color: #ff4444; }
    </style>
</head>
<body>
    <div class="card">
        <h2>SkyeKnet Setup</h2>
        <h3>🤖 Smart Chess Board 🤖</h3>

        <div class="segment">
            <span class="label">Network</span>
            <input id="ssid" placeholder="WiFi Name">
            <input id="pass" type="password" placeholder="Password">
            <button onclick="saveWifi()">Save WiFi</button>
            <div id="wifi-status" class="status" style="display:none"></div>
        </div>

        <div class="segment">
            <span class="label">Game Config</span>
            <select id="mode">
                <option value="pva">Player v AI</option>
                <option value="pvp">Player v Player</option>
            </select>
            <select id="difficulty">
                <option value="easy">Easy</option>
                <option value="medium">Medium</option>
                <option value="hard">Hard</option>
            </select>
            <button class="game-btn" onclick="saveGame()">Save Settings</button>
            <div id="game-status" class="status" style="display:none"></div>
        </div>

        <button class="restart-btn" onclick="saveAndRestart()">💾 Save All & Restart</button>
        <div id="restart-status" class="status" style="display:none"></div>
    </div>

    <script>
    // Pre-fill current saved settings on page load
fetch('/get-settings')
    .then(r => r.json())
    .then(data => {
        if (data.mode)       document.getElementById('mode').value = data.mode;
        if (data.difficulty) document.getElementById('difficulty').value = data.difficulty;
        if (data.ssid)       document.getElementById('ssid').value = data.ssid;
    });

    function saveWifi() {
        const el = document.getElementById('wifi-status');
        el.style.display = 'block'; el.className = 'status';
        el.innerText = 'Saving...';
        const fd = new FormData();
        fd.append('ssid', document.getElementById('ssid').value);
        fd.append('pass', document.getElementById('pass').value);
        fetch('/save-wifi', { method: 'POST', body: fd })
            .then(() => { el.className = 'status ok'; el.innerText = '✓ WiFi saved.'; })
            .catch(() => { el.className = 'status err'; el.innerText = '✗ Failed.'; });
    }

    function saveGame() {
        const el = document.getElementById('game-status');
        el.style.display = 'block'; el.className = 'status';
        el.innerText = 'Saving...';
        const fd = new FormData();
        fd.append('mode', document.getElementById('mode').value);
        fd.append('difficulty', document.getElementById('difficulty').value);
        fetch('/save-game', { method: 'POST', body: fd })
            .then(r => r.json())
            .then(data => {
                el.className = 'status ok';
                el.innerText = '✓ Saved! Mode: ' + data.mode + ' | Diff: ' + data.difficulty;
            })
            .catch(() => { el.className = 'status err'; el.innerText = '✗ Failed.'; });
    }

    function saveAndRestart() {
        const el = document.getElementById('restart-status');
        el.style.display = 'block'; el.className = 'status';
        el.innerText = 'Saving all & rebooting...';

        // Save both WiFi and game settings first, then reboot
        const wifiFd = new FormData();
        wifiFd.append('ssid', document.getElementById('ssid').value);
        wifiFd.append('pass', document.getElementById('pass').value);

        const gameFd = new FormData();
        gameFd.append('mode', document.getElementById('mode').value);
        gameFd.append('difficulty', document.getElementById('difficulty').value);

        Promise.all([
            fetch('/save-wifi', { method: 'POST', body: wifiFd }),
            fetch('/save-game', { method: 'POST', body: gameFd })
        ])
        .then(() => fetch('/save-restart', { method: 'POST' }))
        .then(() => {
            el.className = 'status ok';
            el.innerText = '✓ Rebooting... reconnect in 5s';
        })
        .catch(() => { el.className = 'status err'; el.innerText = '✗ Failed.'; });
    }
    </script>
</body>
</html>
)rawliteral";

// Function to print exactly what is in memory
void printCurrentSettings() {
    preferences.begin("chess-cfg", true);
    ssid = preferences.getString("ssid", "None");
    pass = preferences.getString("pass", "None");
    gameMode = preferences.getString("mode", "None");
    difficulty = preferences.getString("diff", "None");
    preferences.end();

    Serial.println("\n--- Current Stored Settings ---");
    Serial.print("SSID: "); Serial.println(ssid);
    Serial.print("PASS: "); Serial.println(pass);
    Serial.print("MODE: "); Serial.println(gameMode);
    Serial.print("DIFF: "); Serial.println(difficulty);
    Serial.println("-------------------------------\n"); 

}

void handleSaveGame() {
    preferences.begin("chess-cfg", false);
    preferences.putString("mode", configServer.arg("mode"));
    preferences.putString("diff", configServer.arg("difficulty"));
    preferences.end();

    gameMode   = configServer.arg("mode");
    difficulty = configServer.arg("difficulty");
    isAIPlaying = (gameMode != "pvp");

    Serial.println("Game settings saved — Mode: " + gameMode + " | Diff: " + difficulty);
    
    // Send back updated values so the page reflects current state
    String response = "{\"mode\":\"" + gameMode + "\",\"difficulty\":\"" + difficulty + "\"}";
    configServer.send(200, "application/json", response);
}
void handleSaveWifi() {
    String newSSID = configServer.arg("ssid");
    String newPass = configServer.arg("pass");

    // Only overwrite if the user actually provided values
    if (newSSID.length() == 0) {
        Serial.println("WiFi fields empty — keeping existing credentials.");
        configServer.send(200, "text/plain", "OK");
        return;
    }

    preferences.begin("chess-cfg", false);
    preferences.putString("ssid", newSSID);
    preferences.putString("pass", newPass);
    preferences.end();

    ssid     = newSSID;
    password = newPass;

    Serial.println("WiFi credentials saved: " + ssid);
    configServer.send(200, "text/plain", "OK");
}

void handleSaveAndRestart() {
    // Save whatever is currently in preferences (already saved by individual handlers)
    // Just reboot — all values are already written to flash
    configServer.send(200, "text/plain", "Rebooting...");
    Serial.println("Save & Restart triggered. Rebooting now.");
    delay(500);
    ESP.restart();
}
void handleTestWifi() {
    configServer.send(200, "text/plain", "Testing");
    Serial.println("\n[WIFI] Attempting to connect to router...");
    
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(ssid.c_str(), password.c_str());
    
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
        delay(500);
        Serial.print(".");
        attempts++;
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("\n[SUCCESS] Connected to WiFi!");
        Serial.print("IP Address: "); Serial.println(WiFi.localIP());
        WiFi.disconnect();
    } else {
        Serial.println("\n[FAILED] Could not connect. Check SSID/Password.");
    }
}
void loadConfig() {
    preferences.begin("chess-cfg", true);
    ssid       = preferences.getString("ssid", "");
    password   = preferences.getString("pass", "");
    gameMode   = preferences.getString("mode", "pva");
    difficulty = preferences.getString("diff", "medium");
    preferences.end();

    isAIPlaying = (gameMode != "pvp");

    Serial.println("Loaded config — SSID: " + ssid + " | Mode: " + gameMode);
}

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.printf("PSRAM size: %u (must be 8388608)\n", ESP.getPsramSize());
  cameraReady = initCamera();          // moved here, before Wire / FastLED / Preferences
  Wire.begin(LCD_SDA, LCD_SCL);

  // Hardware init first
  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, LED_COUNT);
  FastLED.setBrightness(LED_BRIGHTNESS);
  FastLED.clear();
  FastLED.show();

  pinMode(BTN_P1, INPUT_PULLUP);
  pinMode(BTN_P2, INPUT_PULLUP);

  display1.setBrightness(0x0f);
  display2.setBrightness(0x0f);

  Wire.beginTransmission(0x27);
  lcdPresent = (Wire.endTransmission() == 0);
  Serial.printf("LCD present: %d\n", lcdPresent);
  if (lcdPresent) {
    lcd.init();
    lcd.backlight();
    lcd.createChar(0, pawn);
    scrollCredits();
  }

  // Load saved config from flash
  loadConfig();

// Always try portal if no credentials saved
  if (ssid == "") {
    configMode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP("SkyeKnet_Setup", "chess123");
    dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

    configServer.on("/", []() { configServer.send(200, "text/html", htmlPage); });
    configServer.on("/save-wifi", HTTP_POST, handleSaveWifi);
    configServer.on("/save-game", HTTP_POST, handleSaveGame);
    configServer.on("/save-restart", HTTP_POST, handleSaveAndRestart);
    configServer.on("/get-settings", []() {
        String json = "{\"mode\":\"" + gameMode + 
                      "\",\"difficulty\":\"" + difficulty + 
                      "\",\"ssid\":\"" + ssid + "\"}";
        configServer.send(200, "application/json", json);
    });
    configServer.on("/test-wifi", handleTestWifi);
    configServer.onNotFound([]() {
      configServer.sendHeader("Location", "http://" + WiFi.softAPIP().toString(), true);
      configServer.send(302, "text/plain", "");
    });
    configServer.begin();

    if (lcdPresent) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Connect to WiFi:");
      lcd.setCursor(0, 1);
      lcd.print("SkyeKnet_Setup");
    }

    Serial.println("No WiFi saved. Config portal active.");
    Serial.println("Connect to: SkyeKnet_Setup | Pass: chess123");
    return; // Wait in portal — game doesn't start until configured
  }

  // Credentials exist — attempt WiFi connection (both modes)
  configMode = false;

  Serial.println("Connecting to WiFi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWiFi Connected! IP: " + WiFi.localIP().toString());
    if (cameraReady) {
      startServers();
      Serial.println("Camera: http://" + WiFi.localIP().toString() + "/capture");
    }
    Serial.println("Board vision: on the ESP32 (no PC needed). Last scan picture: http://" + WiFi.localIP().toString() + "/scanview");
    if (lcdPresent) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("Board IP:");
      lcd.setCursor(0, 1);
      lcd.print(WiFi.localIP().toString());
    }
    delay(2500);
  } else {
    // WiFi failed — fine for PvP, AI moves just won't work
    Serial.println(isAIPlaying ? "\nWiFi Failed! AI moves won't work." 
                               : "\nWiFi unavailable. PvP works fine offline.");
  }

  if (lcdPresent) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.write(0);
    lcd.print(" CHESS ENGINE ");
    lcd.setCursor(0, 1);
    lcd.print(isAIPlaying ? "  AI MODE v1.0  " : "  PvP MODE v1.0 ");
  }
  delay(2000);

  if (isAIPlaying) {
    playAIDialogue(aiGreetings[random(0, 2)], true);
  }

  updateClock();

  for (int row = 0; row < 8; row++){
    for (int col = 0; col < 8; col++){
      board[row][col] = initialBoard[row][col];
    }
  }

  for (int row = 0; row < 8; row++){
    for (int col = 0; col < 8; col++){
      simOcc[row][col] = (initialBoard[row][col] != ' ');
    }
  }

  Serial.println("Playing startup animation...");
  fireworkAnimation();
  delay(500);

  Serial.println("Board ready! AI mode initialized.");
  Serial.println("WHITE's turn to move (YOU).");
  Serial.println("Type 'FEN' to see board state, 'AI' to test AI move");
}

void loop() {
  if (configMode) {
    dnsServer.processNextRequest();
    configServer.handleClient();
    return;  // skip all chess logic until configured
}
  unsigned long currentMillis = millis();
  
  // 1. Buttons. TAP = "check my move" (also starts the game), HOLD = "show hints for the piece I lifted"
  bool btnHold = false;
  int btnPressed = pollButtons(btnHold);
  if (btnPressed) {
    handleButtonEvent(btnPressed, btnHold);
    currentMillis = millis();
    lastTick = currentMillis;            // scanning time is not counted against the player's clock
  }

  // 2. Update clock every second
  if (gameStarted && (currentMillis - lastTick >= 1000)) {
    lastTick = currentMillis;
    if (p1Turn && p1Time > 0) p1Time--;
    else if (!p1Turn && p2Time > 0) p2Time--;
    updateClock();
  }

  // Reset system - both buttons held for 3 seconds
  static unsigned long bothButtonsPressedTime = 0;
  static bool resetInProgress = false;

  if (digitalRead(BTN_P1) == LOW && digitalRead(BTN_P2) == LOW) {
    if (!resetInProgress) {
      bothButtonsPressedTime = millis();
      resetInProgress = true;
      Serial.println("Hold both buttons to reset...");
      displayStaticInfo("RESET MODE", "Hold 3 seconds");
    }
    
    if (millis() - bothButtonsPressedTime >= 3000) {
      Serial.println("\n*** RESETTING GAME ***");
      
      for (int row = 0; row < 8; row++){
        for (int col = 0; col < 8; col++){
          board[row][col] = initialBoard[row][col];
          simOcc[row][col] = (initialBoard[row][col] != ' ');
        }
      }
      
      whiteTurn = true;
      gameOver = false;
      winner = ' ';
      gameStarted = false;
      p1Turn = true;
      
      waitingForAIMove = false;
      aiMoveInProgress = false;
      aiMoveFrom = "";
      aiMoveTo = "";
      
      p1Time = START_TIME_SEC;
      p2Time = START_TIME_SEC;
      endedOnTime = false;
      updateClock();
      
      whiteKingMoved = false;
      whiteRookKingsideMoved = false;
      whiteRookQueensideMoved = false;
      blackKingMoved = false;
      blackRookKingsideMoved = false;
      blackRookQueensideMoved = false;
      // Clear saved WiFi to force config portal on next boot
      
      
      enPassantCol = -1;
      enPassantRow = -1;
      halfMoveClock = 0;
    fullMoveNumber = 1;
      
      FastLED.clear();
      FastLED.show();
      
      displayStaticInfo("GAME RESET!", "Ready to Play");
      delay(2000);
      displayStaticInfo("Game Status:", "Press to Start");
      
      Serial.println("Game reset complete. YOUR turn to move.");
      Serial.println("Please ensure all pieces are in starting positions.");
      
      resetInProgress = false;
      bothButtonsPressedTime = 0;
      
      while (digitalRead(BTN_P1) == LOW || digitalRead(BTN_P2) == LOW) {
        delay(50);
      }
      delay(200);
    }
  } else {
    resetInProgress = false;
    bothButtonsPressedTime = 0;
  }

  // 3. Cycle through display information
  if (currentMillis - lastDisplayUpdate >= displayUpdateInterval) {
    lastDisplayUpdate = currentMillis;
    
    switch(displayState) {
      case 0: {
        if (!gameOver && !waitingForAIMove) {
          int whitePieces = countPieces('w');
          int blackPieces = countPieces('b');
          char line2[17];
          sprintf(line2, "You:%d AI:%d", whitePieces, blackPieces);
          displayStaticInfo(whiteTurn ? "> YOUR TURN" : "> AI THINKING", line2);
        } else if (waitingForAIMove) {
          char moveText[17];
          sprintf(moveText, "%s -> %s", aiMoveFrom.c_str(), aiMoveTo.c_str());
          displayStaticInfo("AI Move:", moveText);
        }
        break;
      }
      case 1: {
        if (!gameOver && !waitingForAIMove) {
          if (isAIPlaying && (random(0, 5) == 1)) {
            playAIDialogue(aiRandomLines[random(0, 8)], false);
          } else {
            int materialDiff = calculateMaterial();
            char line2[17];
            if (materialDiff > 0) sprintf(line2, "You +%d", materialDiff);
            else if (materialDiff < 0) sprintf(line2, "AI +%d", -materialDiff);
            else sprintf(line2, "Equal");
            displayStaticInfo("Material:", line2);
          }
        }
        break;
      }
      case 2: {
        if (!gameOver) displayClockInfo();
        break;
      }
case 3: {
        if (gameOver) {
          if (endedOnTime) displayStaticInfo("TIME UP!", winner == 'w' ? "White Wins!" : "Black Wins!");
          else if (winner == 'w') displayStaticInfo("CHECKMATE!", "White Wins!");
          else if (winner == 'b') displayStaticInfo("CHECKMATE!", "Black Wins!");
          else displayStaticInfo("DRAW!", "Stalemate/50mv");
        } else if (!gameStarted) {
          displayStaticInfo("Game Status:", "Press to Start");
        } else if (isKingInCheck('w')) {
          displayStaticInfo("WARNING!", "White in Check!");
        } else if (isKingInCheck('b')) {
          displayStaticInfo("WARNING!", "Black in Check!");
        } else if (p1Time == 0) {
          displayStaticInfo("TIME UP!", "Black Wins!");
          gameOver = true;
          endedOnTime = true;
          winner = 'b';
        } else if (p2Time == 0) {
          displayStaticInfo("TIME UP!", "White Wins!");
          gameOver = true;
          endedOnTime = true;
          winner = 'w';
        } else {
          displayStaticInfo("Game Status:", "In Progress");
        }
        break;
      }
    }
    
    displayState = (displayState + 1) % 4;
  }
  
  handleSerialCommands();

  if (gameOver) {
    delay(100);
    return;
  }

  delay(30);
}

void fireworkAnimation() {
  CRGB colors[] = {CRGB::Red, CRGB::Orange, CRGB::Yellow, CRGB::Green, CRGB::Blue, CRGB::Purple};
  int colorIndex = 0;
  float centerX = 3.5;
  float centerY = 3.5;
  for (float radius = 0; radius <= 6; radius += 0.3) {
    FastLED.clear();
    for (int row = 0; row < 8; row++) {
      for (int col = 0; col < 8; col++) {
        float dist = sqrt(pow(col - centerX, 2) + pow(row - centerY, 2));
        if (dist <= radius) {
          leds[getPixelIndex(row, col)] = colors[colorIndex % 6];
        }
      }
    }
    FastLED.show();
    colorIndex++;
    delay(50);
  }
  delay(200);
  for (float radius = 6; radius >= 0; radius -= 0.3) {
    FastLED.clear();
    for (int row = 0; row < 8; row++) {
      for (int col = 0; col < 8; col++) {
        float dist = sqrt(pow(col - centerX, 2) + pow(row - centerY, 2));
        if (dist <= radius) {
          leds[getPixelIndex(row, col)] = colors[(colorIndex + 3) % 6];
        }
      }
    }
    FastLED.show();
    colorIndex++;
    delay(50);
  }
  FastLED.clear();
  FastLED.show();
}

void startGameAnimation() {
  for (int i = 0; i < LED_COUNT; i++) {
    leds[i] = CRGB::Green;
    FastLED.show();
    delay(15);
  }
  delay(300);
  FastLED.clear();
  FastLED.show();
  delay(100);
  fill_solid(leds, LED_COUNT, CRGB::Green);
  FastLED.show();
  delay(200);
  FastLED.clear();
  FastLED.show();
}

void captureAnimation() {
  for (int pulse = 0; pulse < 3; pulse++) {
    fill_solid(leds, LED_COUNT, (pulse % 2 == 0) ? CRGB::Red : CRGB::Orange);
    FastLED.show();
    delay(150);
  }
  FastLED.clear();
  FastLED.show();
}

void promotionAnimation(int col) {
  for (int step = 0; step < 16; step++) {
    for (int row = 0; row < 8; row++) {
      setSquareColor(row, col, ((step + row) % 8 < 4) ? PROMOTION_COLOR : CRGB::Black);

    }
    FastLED.show();
    delay(100);
  }
}

void checkForPromotion(int targetRow, int targetCol, char piece) {
  if ((piece == 'P' && targetRow == 7) || (piece == 'p' && targetRow == 0)) {
    bool isWhite = (piece == 'P');
    Serial.print(isWhite ? "White" : "Black");
    Serial.print(" pawn promoted to Queen at ");
    Serial.print((char)('a' + targetCol));
    Serial.println(isWhite ? "8" : "1");
    
    promotionAnimation(targetCol);
    board[targetRow][targetCol] = isWhite ? 'Q' : 'q';
    
    Serial.println("Please swap the pawn for a queen, then press your button");
    displayStaticInfo("PROMOTION!", "Swap Queen, tap");
    int promoBtn = (isWhite || isAIPlaying) ? BTN_P1 : BTN_P2;
    while (digitalRead(promoBtn) == LOW) delay(10);      // finish any press still in progress

    unsigned long lastBlink = millis();
    bool blinkOn = true;
    setSquareColor(targetRow, targetCol, PROMOTION_COLOR);
    FastLED.show();
    while (true) {
      if (millis() - lastBlink >= 250) {
        lastBlink = millis();
        blinkOn = !blinkOn;
        setSquareColor(targetRow, targetCol, blinkOn ? PROMOTION_COLOR : CRGB::Black);
        FastLED.show();
      }
      if (digitalRead(promoBtn) == LOW) {
        delay(40);
        if (digitalRead(promoBtn) == LOW) break;
      }
      delay(5);
    }
    while (digitalRead(promoBtn) == LOW) delay(10);

    Serial.println("Queen placed, promotion complete");
    
    for (int i = 0; i < 3; i++) {
      setSquareColor(targetRow, targetCol, PROMOTION_COLOR);
      FastLED.show();
      delay(100);
      setSquareColor(targetRow, targetCol, CRGB::Black);
      FastLED.show();
      delay(100);
    }
  }
}


void getPossibleMoves(int row, int col, int &moveCount, int moves[][2]) {
  moveCount = 0;
  char piece = board[row][col];
  
  if (piece == ' ') return;
  
  char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
  char pieceType = (piece >= 'a' && piece <= 'z') ? piece - 32 : piece;

  switch(pieceType) {
    case 'P': {
      int direction = (pieceColor == 'w') ? 1 : -1;
      
      if (row + direction >= 0 && row + direction < 8 && board[row + direction][col] == ' ') {
        moves[moveCount][0] = row + direction;
        moves[moveCount][1] = col;
        moveCount++;
        
        if ((pieceColor == 'w' && row == 1) || (pieceColor == 'b' && row == 6)) {
          if (board[row + 2*direction][col] == ' ') {
            moves[moveCount][0] = row + 2*direction;
            moves[moveCount][1] = col;
            moveCount++;
          }
        }
      }
      
      int captureColumns[] = {col-1, col+1};
      for (int i = 0; i < 2; i++) {
        int newRow = row + direction;
        int newCol = captureColumns[i];
        if (newCol >= 0 && newCol < 8 && newRow >= 0 && newRow < 8) {
          char targetPiece = board[newRow][newCol];
          if (targetPiece != ' ' && 
              ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') || 
               (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z'))) {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          }
          
          else if (newCol == enPassantCol && newRow == enPassantRow) {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          }
        }
      }
      break;
    }
    
    case 'R': {
      int directions[4][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}};
      for (int d = 0; d < 4; d++) {
        for (int step = 1; step < 8; step++) {
          int newRow = row + step * directions[d][0];
          int newCol = col + step * directions[d][1];
          if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
          char targetPiece = board[newRow][newCol];
          if (targetPiece == ' ') {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          } else {
            if ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') ||
                (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z')) {
              moves[moveCount][0] = newRow;
              moves[moveCount][1] = newCol;
              moveCount++;
            }
            break;
          }
        }
      }
      break;
    }
    
    case 'N': {
      int knightMoves[8][2] = {{2,1}, {1,2}, {-1,2}, {-2,1},
                                {-2,-1}, {-1,-2}, {1,-2}, {2,-1}};
      for (int i = 0; i < 8; i++) {
        int newRow = row + knightMoves[i][0];
        int newCol = col + knightMoves[i][1];
        if (newRow >= 0 && newRow < 8 && newCol >= 0 && newCol < 8) {
          char targetPiece = board[newRow][newCol];
          if (targetPiece == ' ' || 
              ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') ||
               (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z'))) {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          }
        }
      }
      break;
    }
    
    case 'B': {
      int directions[4][2] = {{1,1}, {1,-1}, {-1,1}, {-1,-1}};
      for (int d = 0; d < 4; d++) {
        for (int step = 1; step < 8; step++) {
          int newRow = row + step * directions[d][0];
          int newCol = col + step * directions[d][1];
          if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
          char targetPiece = board[newRow][newCol];
          if (targetPiece == ' ') {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          } else {
            if ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') ||
                (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z')) {
              moves[moveCount][0] = newRow;
              moves[moveCount][1] = newCol;
              moveCount++;
            }
            break;
          }
        }
      }
      break;
    }
    
    case 'Q': {
      int directions[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1}, 
                               {1,1}, {1,-1}, {-1,1}, {-1,-1}};
      for (int d = 0; d < 8; d++) {
        for (int step = 1; step < 8; step++) {
          int newRow = row + step * directions[d][0];
          int newCol = col + step * directions[d][1];
          if (newRow < 0 || newRow >= 8 || newCol < 0 || newCol >= 8) break;
          char targetPiece = board[newRow][newCol];
          if (targetPiece == ' ') {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          } else {
            if ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') ||
                (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z')) {
              moves[moveCount][0] = newRow;
              moves[moveCount][1] = newCol;
              moveCount++;
            }
            break;
          }
        }
      }
      break;
    }
    
    case 'K': {
      int kingMoves[8][2] = {{1,0}, {-1,0}, {0,1}, {0,-1},
                              {1,1}, {1,-1}, {-1,1}, {-1,-1}};
      for (int i = 0; i < 8; i++) {
        int newRow = row + kingMoves[i][0];
        int newCol = col + kingMoves[i][1];
        if (newRow >= 0 && newRow < 8 && newCol >= 0 && newCol < 8) {
          char targetPiece = board[newRow][newCol];
          if (targetPiece == ' ' || 
              ((pieceColor == 'w' && targetPiece >= 'a' && targetPiece <= 'z') ||
               (pieceColor == 'b' && targetPiece >= 'A' && targetPiece <= 'Z'))) {
            moves[moveCount][0] = newRow;
            moves[moveCount][1] = newCol;
            moveCount++;
          }
        }
      }
      
      if (pieceColor == 'w' && !whiteKingMoved && !isKingInCheck('w')) {
        if (!whiteRookKingsideMoved && 
            board[0][5] == ' ' && board[0][6] == ' ' &&
            !isSquareAttacked(0, 5, 'b') && !isSquareAttacked(0, 6, 'b')) {
          moves[moveCount][0] = 0;
          moves[moveCount][1] = 6;
          moveCount++;
        }
        if (!whiteRookQueensideMoved && 
            board[0][1] == ' ' && board[0][2] == ' ' && board[0][3] == ' ' &&
            !isSquareAttacked(0, 2, 'b') && !isSquareAttacked(0, 3, 'b')) {
          moves[moveCount][0] = 0;
          moves[moveCount][1] = 2;
          moveCount++;
        }
      }
      
      if (pieceColor == 'b' && !blackKingMoved && !isKingInCheck('b')) {
        if (!blackRookKingsideMoved && 
            board[7][5] == ' ' && board[7][6] == ' ' &&
            !isSquareAttacked(7, 5, 'w') && !isSquareAttacked(7, 6, 'w')) {
          moves[moveCount][0] = 7;
          moves[moveCount][1] = 6;
          moveCount++;
        }
        if (!blackRookQueensideMoved && 
            board[7][1] == ' ' && board[7][2] == ' ' && board[7][3] == ' ' &&
            !isSquareAttacked(7, 2, 'w') && !isSquareAttacked(7, 3, 'w')) {
          moves[moveCount][0] = 7;
          moves[moveCount][1] = 2;
          moveCount++;
        }
      }
      break;
    }
  }
}

void updateClock() {
  display1.showNumberDecEx(p1Time / 60 * 100 + p1Time % 60, 0x40, true);
  display2.showNumberDecEx(p2Time / 60 * 100 + p2Time % 60, 0x40, true);
}

void displayClockInfo() {
  if (!lcdPresent) return;
  char line1[17], line2[17];
  sprintf(line1, isAIPlaying ? "You:  %02d:%02d" : "White:%02d:%02d", p1Time / 60, p1Time % 60);
  sprintf(line2, isAIPlaying ? "AI:   %02d:%02d" : "Black:%02d:%02d", p2Time / 60, p2Time % 60);
  lcd.setCursor(0, 0);
  lcd.print("                ");
  lcd.setCursor(0, 0);
  lcd.print(line1);
  lcd.setCursor(0, 1);
  lcd.print("                ");
  lcd.setCursor(0, 1);
  lcd.print(line2);
}

void scrollCredits() {
  if (!lcdPresent) return;
  String line1 = "    Made by     ";
  String line2 = "      Moutmayen Nafis & Abid Elhan      ";
  lcd.setCursor(0, 0);
  lcd.print(line1);
  for (int pos = 0; pos < (int)line2.length() - 16; pos++) {
    lcd.setCursor(0, 1);
    lcd.print(line2.substring(pos, pos + 16));
    delay(200);
  }
}

void playAIDialogue(const char* text, bool slowScroll) {
  if (!lcdPresent) return;
  String message = String(text);
  String paddedMessage = "                " + message + "                ";
  int scrollDelay = slowScroll ? 100 : 15;
  int scrollStep = slowScroll ? 1 : 3;
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("[SkyeKnet AI]");
  for (int pos = 0; pos < (int)paddedMessage.length() - 16; pos += scrollStep) {
    lcd.setCursor(0, 1);
    lcd.print(paddedMessage.substring(pos, pos + 16));
    delay(scrollDelay);
  }
  delay(300);
  lcd.clear();
}

void displayStaticInfo(const char* top, const char* bottom) {
  static String lastTop, lastBottom;
  if (lastTop != top || lastBottom != bottom) {
    Serial.print("[LCD] "); Serial.print(top); Serial.print(" | "); Serial.println(bottom);
    lastTop = top; lastBottom = bottom;
  }
  if (!lcdPresent) return;
  lcd.setCursor(0, 0);
  lcd.print("                ");
  lcd.setCursor(0, 0);
  lcd.print(top);
  lcd.setCursor(0, 1);
  lcd.print("                ");
  lcd.setCursor(0, 1);
  lcd.print(bottom);
}

int countPieces(char color) {
  int count = 0;
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char piece = board[r][c];
      if (piece == ' ') continue;
      char pieceColor = (piece >= 'a' && piece <= 'z') ? 'b' : 'w';
      if (pieceColor == color) count++;
    }
  }
  return count;
}

int calculateMaterial() {
  int whiteMaterial = 0, blackMaterial = 0;
  for (int r = 0; r < 8; r++) {
    for (int c = 0; c < 8; c++) {
      char piece = board[r][c];
      if (piece == ' ') continue;
      
      int value = 0;
      char p = (piece >= 'a' && piece <= 'z') ? piece - 32 : piece;
      if (p == 'P') value = 1;
      else if (p == 'N' || p == 'B') value = 3;
      else if (p == 'R') value = 5;
      else if (p == 'Q') value = 9;
      
      if (piece >= 'a' && piece <= 'z') blackMaterial += value;
      else whiteMaterial += value;
    }
  }
  return whiteMaterial - blackMaterial;
}