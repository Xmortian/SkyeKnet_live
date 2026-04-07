/*
 * TETRIS for NeoPixel LED Chess Board
 * 8x8 grid with 2 LEDs per square
 * Control via Serial Monitor: a=left, d=right, s=rotate, space=drop
 */

#include <FastLED.h>

// LED Configuration
#define LED_PIN 2
#define LED_COUNT 136
#define BRIGHTNESS 100
#define LEDS_PER_ROW 17

// Game Configuration
#define BOARD_WIDTH 8
#define BOARD_HEIGHT 8
#define EMPTY 0
#define FALLING 1
#define LANDED 2

// LED colors
CRGB leds[LED_COUNT];
const CRGB COLORS[] = {
  CRGB::Black,      // 0: Empty
  CRGB::Cyan,       // 1: I-piece
  CRGB::Blue,       // 2: J-piece
  CRGB::Orange,     // 3: L-piece
  CRGB::Yellow,     // 4: O-piece
  CRGB::Green,      // 5: S-piece
  CRGB::Magenta,    // 6: Z-piece
  CRGB::Red         // 7: T-piece
};

// Tetromino definitions
const int TETROMINOS[7][4][4] = {
  // I-piece
  {{0,0,0,0},
   {1,1,1,1},
   {0,0,0,0},
   {0,0,0,0}},
  
  // J-piece
  {{2,0,0,0},
   {2,2,2,0},
   {0,0,0,0},
   {0,0,0,0}},
  
  // L-piece
  {{0,0,3,0},
   {3,3,3,0},
   {0,0,0,0},
   {0,0,0,0}},
  
  // O-piece
  {{0,0,0,0},
   {0,4,4,0},
   {0,4,4,0},
   {0,0,0,0}},
  
  // S-piece
  {{0,5,5,0},
   {5,5,0,0},
   {0,0,0,0},
   {0,0,0,0}},
  
  // Z-piece
  {{6,6,0,0},
   {0,6,6,0},
   {0,0,0,0},
   {0,0,0,0}},
  
  // T-piece
  {{0,7,0,0},
   {7,7,7,0},
   {0,0,0,0},
   {0,0,0,0}}
};

// Game state
int board[BOARD_HEIGHT][BOARD_WIDTH] = {0};
int currentPiece[4][4] = {0};
int pieceType = 0;
int pieceX = 3;
int pieceY = 0;
bool gameRunning = true;
unsigned long lastFallTime = 0;
const int FALL_DELAY = 2000; // milliseconds

// Function to convert board coordinates to LED index
// col: 0=a, 1=b, 2=c, 3=d, 4=e, 5=f, 6=g, 7=h
// row: 0-indexed, 0=row1(odd), 1=row2(even), etc.
// Each row has 17 LEDs: [0-7] left segment, [8] offset, [9-16] right segment

int getPixelIndex(int row, int col) {
  int rowStart = row * LEDS_PER_ROW; // LEDS_PER_ROW = 17

  if (row % 2 == 0) {
    // Odd rows (row 0,2,4,6): snake goes LEFT to RIGHT physically
    // a(0)-d(3) are on the LEFT segment (indices 0,2,4,6)
    // e(4)-h(7) are on the RIGHT segment (indices 9,11,13,15)
    if (col <= 3) {
      // a=0, b=2, c=4, d=6
      return rowStart + (col * 2);
    } else {
      // e=9, f=11, g=13, h=15
      return rowStart + 9 + ((col - 4) * 2);
    }
  } else {
    // Even rows (row 1,3,5,7): snake goes RIGHT to LEFT physically
    // h(7)-e(4) are on the LEFT segment, reversed: h=0, g=2, f=4, e=6
    // d(3)-a(0) are on the RIGHT segment, reversed: d=9, c=11, b=13, a=15
    if (col >= 4) {
      // h=0, g=2, f=4, e=6
      return rowStart + ((7 - col) * 2);
    } else {
      // d=9, c=11, b=13, a=15
      return rowStart + 9 + ((3 - col) * 2);
    }
  }
}

// Set a square's color (both LEDs)
void setSquareColor(int row, int col, CRGB color) {
  if (row < 0 || row >= BOARD_HEIGHT || col < 0 || col >= BOARD_WIDTH) return;
  int idx = getPixelIndex(row, col);
  leds[idx] = color;
  leds[idx + 1] = color;
}

// Draw the current game state
void drawBoard() {
  FastLED.clear();
  
  // Draw landed blocks
  for (int row = 0; row < BOARD_HEIGHT; row++) {
    for (int col = 0; col < BOARD_WIDTH; col++) {
      if (board[row][col] > 0) {
        setSquareColor(row, col, COLORS[board[row][col]]);
      }
    }
  }
  
  // Draw falling piece
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      if (currentPiece[r][c] > 0) {
        int boardRow = pieceY + r;
        int boardCol = pieceX + c;
        if (boardRow >= 0 && boardRow < BOARD_HEIGHT && 
            boardCol >= 0 && boardCol < BOARD_WIDTH) {
          setSquareColor(boardRow, boardCol, COLORS[currentPiece[r][c]]);
        }
      }
    }
  }
  
  FastLED.show();
}

// Check if current piece collides with board
bool checkCollision(int newX, int newY, int piece[4][4]) {
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      if (piece[r][c] > 0) {
        int boardRow = newY + r;
        int boardCol = newX + c;
        
        // Check boundaries
        if (boardRow >= BOARD_HEIGHT || boardCol < 0 || boardCol >= BOARD_WIDTH) {
          return true;
        }
        
        // Check collision with landed blocks
        if (boardRow >= 0 && board[boardRow][boardCol] > 0) {
          return true;
        }
      }
    }
  }
  return false;
}

// Rotate piece clockwise
void rotatePiece() {
  int rotated[4][4] = {0};
  
  // Rotate the current piece
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      rotated[c][3 - r] = currentPiece[r][c];
    }
  }
  
  // Check if rotation is valid
  if (!checkCollision(pieceX, pieceY, rotated)) {
    memcpy(currentPiece, rotated, sizeof(rotated));
  }
}

// Lock the current piece in place
void lockPiece() {
  // Copy piece to board
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      if (currentPiece[r][c] > 0) {
        int boardRow = pieceY + r;
        int boardCol = pieceX + c;
        if (boardRow >= 0 && boardRow < BOARD_HEIGHT && 
            boardCol >= 0 && boardCol < BOARD_WIDTH) {
          board[boardRow][boardCol] = currentPiece[r][c];
        }
      }
    }
  }
  
  // Check for completed lines
  checkLines();
  
  // Spawn new piece
  spawnNewPiece();
}

// Check and clear completed lines
void checkLines() {
  for (int row = BOARD_HEIGHT - 1; row >= 0; row--) {
    bool lineComplete = true;
    
    // Check if row is full
    for (int col = 0; col < BOARD_WIDTH; col++) {
      if (board[row][col] == 0) {
        lineComplete = false;
        break;
      }
    }
    
    // If line complete, clear it and shift everything down
    if (lineComplete) {
      // Clear line animation
      for (int flash = 0; flash < 3; flash++) {
        for (int col = 0; col < BOARD_WIDTH; col++) {
          setSquareColor(row, col, CRGB::White);
        }
        FastLED.show();
        delay(100);
        drawBoard();
        delay(100);
      }
      
      // Shift all rows above down
      for (int r = row; r > 0; r--) {
        for (int col = 0; col < BOARD_WIDTH; col++) {
          board[r][col] = board[r-1][col];
        }
      }
      
      // Clear top row
      for (int col = 0; col < BOARD_WIDTH; col++) {
        board[0][col] = 0;
      }
      
      row++; // Check the same row again
    }
  }
}

// Spawn a new random piece
void spawnNewPiece() {
  pieceType = random(0, 7);
  pieceX = 3;
  pieceY = 0;
  
  // Copy tetromino to current piece
  for (int r = 0; r < 4; r++) {
    for (int c = 0; c < 4; c++) {
      currentPiece[r][c] = TETROMINOS[pieceType][r][c];
    }
  }
  
  // Check if game over
  if (checkCollision(pieceX, pieceY, currentPiece)) {
    gameRunning = false;
    gameOverAnimation();
  }
}

// Game over animation
void gameOverAnimation() {
  for (int i = 0; i < 3; i++) {
    fill_solid(leds, LED_COUNT, CRGB::Red);
    FastLED.show();
    delay(300);
    FastLED.clear();
    FastLED.show();
    delay(300);
  }
}

// Process serial commands
void handleSerialCommands() {
  if (Serial.available() > 0) {
    char cmd = Serial.read();
    
    if (!gameRunning) {
      if (cmd == 'r' || cmd == 'R') {
        resetGame();
      }
      return;
    }
    
    switch(cmd) {
      case 'd': // Move left
      case 'A':
        if (!checkCollision(pieceX - 1, pieceY, currentPiece)) {
          pieceX--;
          drawBoard();
        }
        break;
        
      case 'a': // Move right
      case 'D':
        if (!checkCollision(pieceX + 1, pieceY, currentPiece)) {
          pieceX++;
          drawBoard();
        }
        break;
        
      case 's': // Rotate
      case 'S':
        rotatePiece();
        drawBoard();
        break;
        
      case ' ': // Hard drop (spacebar)
        while (!checkCollision(pieceX, pieceY + 1, currentPiece)) {
          pieceY++;
        }
        lockPiece();
        drawBoard();
        break;
    }
  }
}

// Reset the game
void resetGame() {
  // Clear board
  for (int row = 0; row < BOARD_HEIGHT; row++) {
    for (int col = 0; col < BOARD_WIDTH; col++) {
      board[row][col] = 0;
    }
  }
  
  gameRunning = true;
  spawnNewPiece();
  drawBoard();
  
  Serial.println("\n=== TETRIS RESET ===");
  printInstructions();
}

// Print instructions
void printInstructions() {
  Serial.println("\n=== TETRIS CONTROLS ===");
  Serial.println("a - Move left");
  Serial.println("d - Move right");
  Serial.println("s - Rotate");
  Serial.println("space - Hard drop");
  Serial.println("r - Reset game");
  Serial.println("=====================\n");
}

// Setup
void setup() {
  Serial.begin(115200);
  delay(100);
  
  FastLED.addLeds<WS2812B, LED_PIN, GRB>(leds, LED_COUNT);
  FastLED.setBrightness(BRIGHTNESS);
  
  randomSeed(analogRead(0));
  
  // Startup animation
  startupAnimation();
  
  resetGame();
  printInstructions();
  
  lastFallTime = millis();
}

// Startup animation
void startupAnimation() {
  // Rainbow wave
  for (int i = 0; i < LED_COUNT; i++) {
    leds[i] = CHSV(i * 10, 255, 255);
  }
  FastLED.show();
  delay(1000);
  
  // Flash white
  fill_solid(leds, LED_COUNT, CRGB::White);
  FastLED.show();
  delay(500);
  
  FastLED.clear();
  FastLED.show();
  delay(200);
}

// Main loop
void loop() {
  if (gameRunning) {
    unsigned long currentTime = millis();
    
    // Automatic falling
    if (currentTime - lastFallTime >= FALL_DELAY) {
      if (!checkCollision(pieceX, pieceY + 1, currentPiece)) {
        pieceY++;
      } else {
        lockPiece();
      }
      drawBoard();
      lastFallTime = currentTime;
    }
  }
  
  handleSerialCommands();
  delay(10);
}
