#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <LovyanGFX.hpp>
#include <TJpg_Decoder.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <vector>

#define TFT_SCK 12
#define TFT_MOSI 11
#define TFT_DC 9
#define TFT_RST 8
#define TFT_CS -1

#define SD_SCK 6
#define SD_MOSI 7
#define SD_MISO 5
#define SD_CS 4

#define I2S_BCLK 15
#define I2S_LRC 16
#define I2S_DIN 17

#define BOOT_BTN_PIN 0

static const uint32_t FIXED_PLAYBACK_FPS = 25;
static const size_t STREAM_BUF_BYTES = 1048576;
static const size_t SD_READ_CHUNK_BYTES = 32768;
static const size_t MAX_JPEG_BYTES = 98304;
static const size_t MAX_AUDIO_PACKET = 16384;
static const size_t AUDIO_RING_BYTES = 65536;

static const int LCD_W = 320;
static const int LCD_H = 240;

static const uint32_t DEBOUNCE_MS = 35;
static const uint32_t LONG_PRESS_MS = 500;

struct __attribute__((packed)) Mjp2Header {
  char magic[4];
  uint16_t width;
  uint16_t height;
  uint16_t fps;
  uint32_t sampleRate;
};

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 _panel_instance;
  lgfx::Bus_SPI _bus_instance;

public:
  LGFX() {
    {
      auto cfg = _bus_instance.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = TFT_SCK;
      cfg.pin_mosi = TFT_MOSI;
      cfg.pin_miso = -1;
      cfg.pin_dc = TFT_DC;
      _bus_instance.config(cfg);
      _panel_instance.setBus(&_bus_instance);
    }

    {
      auto cfg = _panel_instance.config();
      cfg.pin_cs = TFT_CS;
      cfg.pin_rst = TFT_RST;
      cfg.pin_busy = -1;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.dummy_read_pixel = 8;
      cfg.dummy_read_bits = 1;
      cfg.readable = false;
      cfg.invert = false;
      cfg.rgb_order = false;
      cfg.dlen_16bit = false;
      cfg.bus_shared = false;
      _panel_instance.config(cfg);
    }

    setPanel(&_panel_instance);
  }
};

LGFX tft;
SPIClass sdSpi(HSPI);
File mediaFile;

std::vector<String> videoList;
int selectedIdx = 0;
int scrollOffset = 0;
static const int VISIBLE_ROWS = 7;

enum PlayerState {
  STATE_MENU,
  STATE_PLAYING
};

volatile PlayerState currentState = STATE_MENU;
volatile bool playbackActive = false;
volatile bool stopRequested = false;
volatile bool sdReaderStopped = true;
volatile bool decoderStopped = true;
volatile bool displayStopped = true;

uint8_t *streamBuf[2] = { nullptr, nullptr };
volatile size_t streamBufLen[2] = { 0, 0 };
volatile bool streamBufEof[2] = { false, false };
QueueHandle_t emptyStreamQueue = nullptr;
QueueHandle_t fullStreamQueue = nullptr;

int activeReadBufIdx = -1;
size_t activeReadPos = 0;

uint8_t *sdDmaBounce = nullptr;

size_t streamRead(void *dst, size_t len) {
  uint8_t *out = (uint8_t *)dst;
  size_t totalRead = 0;

  while (totalRead < len) {
    if (activeReadBufIdx < 0) {
      while (playbackActive && !stopRequested) {
        int nextIdx = -1;
        if (xQueueReceive(fullStreamQueue, &nextIdx, pdMS_TO_TICKS(10)) == pdTRUE) {
          activeReadBufIdx = nextIdx;
          activeReadPos = 0;
          break;
        }
      }
      if (activeReadBufIdx < 0) break;
    }

    size_t avail = streamBufLen[activeReadBufIdx] - activeReadPos;
    if (avail == 0) {
      bool wasEof = streamBufEof[activeReadBufIdx];
      int doneIdx = activeReadBufIdx;
      activeReadBufIdx = -1;
      activeReadPos = 0;
      streamBufLen[doneIdx] = 0;
      streamBufEof[doneIdx] = false;
      xQueueSend(emptyStreamQueue, &doneIdx, portMAX_DELAY);
      if (wasEof) break;
      continue;
    }

    size_t chunk = min(avail, len - totalRead);
    memcpy(out + totalRead, streamBuf[activeReadBufIdx] + activeReadPos, chunk);
    activeReadPos += chunk;
    totalRead += chunk;
  }
  return totalRead;
}

void streamSkip(size_t len) {
  size_t remaining = len;

  while (remaining > 0) {
    if (activeReadBufIdx < 0) {
      while (playbackActive && !stopRequested) {
        int nextIdx = -1;
        if (xQueueReceive(fullStreamQueue, &nextIdx, pdMS_TO_TICKS(10)) == pdTRUE) {
          activeReadBufIdx = nextIdx;
          activeReadPos = 0;
          break;
        }
      }
      if (activeReadBufIdx < 0) break;
    }

    size_t avail = streamBufLen[activeReadBufIdx] - activeReadPos;
    if (avail == 0) {
      bool wasEof = streamBufEof[activeReadBufIdx];
      int doneIdx = activeReadBufIdx;
      activeReadBufIdx = -1;
      activeReadPos = 0;
      streamBufLen[doneIdx] = 0;
      streamBufEof[doneIdx] = false;
      xQueueSend(emptyStreamQueue, &doneIdx, portMAX_DELAY);
      if (wasEof) break;
      continue;
    }

    size_t step = min(avail, remaining);
    activeReadPos += step;
    remaining -= step;
  }
}

void resetStreamBuffers() {
  activeReadBufIdx = -1;
  activeReadPos = 0;
  streamBufLen[0] = 0;
  streamBufLen[1] = 0;
  streamBufEof[0] = false;
  streamBufEof[1] = false;
  xQueueReset(fullStreamQueue);
  xQueueReset(emptyStreamQueue);
  int idx0 = 0;
  int idx1 = 1;
  xQueueSend(emptyStreamQueue, &idx0, 0);
  xQueueSend(emptyStreamQueue, &idx1, 0);
}

QueueHandle_t readyFrameQueue = nullptr;
QueueHandle_t freeFrameQueue = nullptr;

uint16_t vidW = 0;
uint16_t vidH = 0;
uint32_t targetFps = FIXED_PLAYBACK_FPS;
uint32_t framePeriodUs = 1000000UL / FIXED_PLAYBACK_FPS;
uint32_t audioSampleRate = 22050;
uint32_t activeI2sRate = 0;
int drawXOffset = 0;
int drawYOffset = 0;

uint16_t *frameBuf[2] = { nullptr, nullptr };
size_t frameBufCap[2] = { 0, 0 };
uint16_t *activeDecodeTarget = nullptr;
uint8_t *mjpegBuf = nullptr;
uint8_t *audioReadBuf = nullptr;

uint8_t *audioRing = nullptr;
volatile size_t ringHead = 0;
volatile size_t ringTail = 0;

volatile uint64_t totalAudioBytesPlayed = 0;
double bytesPerVideoFrame = 1764.0;

size_t ringAvailable() {
  size_t h = ringHead, t = ringTail;
  return (h >= t) ? (h - t) : (AUDIO_RING_BYTES - t + h);
}

size_t ringFree() {
  return AUDIO_RING_BYTES - 1 - ringAvailable();
}

void ringPush(const uint8_t *data, size_t len) {
  if (len > ringFree()) len = ringFree();
  size_t h = ringHead;
  size_t first = min(len, AUDIO_RING_BYTES - h);
  memcpy(&audioRing[h], data, first);
  if (len > first) {
    memcpy(&audioRing[0], data + first, len - first);
  }
  ringHead = (h + len) % AUDIO_RING_BYTES;
}

size_t ringPop(uint8_t *dst, size_t maxLen) {
  size_t avail = ringAvailable();
  size_t len = min(avail, maxLen);
  if (len == 0) return 0;
  size_t t = ringTail;
  size_t first = min(len, AUDIO_RING_BYTES - t);
  memcpy(dst, &audioRing[t], first);
  if (len > first) {
    memcpy(dst + first, &audioRing[0], len - first);
  }
  ringTail = (t + len) % AUDIO_RING_BYTES;
  return len;
}

bool tjpgOutputCallback(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t *bitmap) {
  if (!activeDecodeTarget || !bitmap || vidW == 0 || vidH == 0) return false;
  if (y >= (int)vidH || x >= (int)vidW) return true;

  for (int row = 0; row < (int)h; row++) {
    int dy = (int)y + row;
    if (dy < 0 || dy >= (int)vidH) continue;

    int dxStart = (int)x;
    int copyCols = (int)w;
    int srcColOffset = 0;

    if (dxStart < 0) {
      srcColOffset = -dxStart;
      copyCols -= srcColOffset;
      dxStart = 0;
    }
    if (dxStart + copyCols > (int)vidW) {
      copyCols = (int)vidW - dxStart;
    }

    if (copyCols > 0) {
      memcpy(
        &activeDecodeTarget[dy * vidW + dxStart],
        &bitmap[row * (int)w + srcColOffset],
        (size_t)copyCols * sizeof(uint16_t));
    }
  }
  return true;
}

static i2s_chan_handle_t txChan = nullptr;

void setupOrUpdateI2S(uint32_t sampleRate) {
  if (!txChan) {
    i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chanCfg.dma_desc_num = 6;
    chanCfg.dma_frame_num = 512;
    chanCfg.auto_clear = true;

    ESP_ERROR_CHECK(i2s_new_channel(&chanCfg, &txChan, nullptr));

    i2s_std_config_t stdCfg = {
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
      .gpio_cfg = {
        .mclk = I2S_GPIO_UNUSED,
        .bclk = (gpio_num_t)I2S_BCLK,
        .ws = (gpio_num_t)I2S_LRC,
        .dout = (gpio_num_t)I2S_DIN,
        .din = I2S_GPIO_UNUSED,
        .invert_flags = {
          .mclk_inv = false,
          .bclk_inv = false,
          .ws_inv = false,
        },
      },
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(txChan, &stdCfg));
    ESP_ERROR_CHECK(i2s_channel_enable(txChan));
    activeI2sRate = sampleRate;
  } else if (activeI2sRate != sampleRate) {
    i2s_channel_disable(txChan);
    i2s_std_clk_config_t clkCfg = I2S_STD_CLK_DEFAULT_CONFIG(sampleRate);
    i2s_channel_reconfig_std_clock(txChan, &clkCfg);
    i2s_channel_enable(txChan);
    activeI2sRate = sampleRate;
  }
}

void scanVideosOnSD() {
  videoList.clear();
  File root = SD.open("/");
  if (!root) {
    Serial.println("Failed to open SD root");
    return;
  }

  File entry = root.openNextFile();
  while (entry) {
    if (!entry.isDirectory()) {
      String name = String(entry.name());
      if (!name.startsWith("/")) {
        name = "/" + name;
      }
      String lower = name;
      lower.toLowerCase();
      int slashPos = name.lastIndexOf('/');
      String baseName = (slashPos >= 0) ? name.substring(slashPos + 1) : name;

      if (lower.endsWith(".mjp") && !baseName.startsWith(".")) {
        videoList.push_back(name);
      }
    }
    entry.close();
    entry = root.openNextFile();
  }
  root.close();

  for (size_t i = 0; i < videoList.size(); i++) {
    for (size_t j = i + 1; j < videoList.size(); j++) {
      if (videoList[j].compareTo(videoList[i]) < 0) {
        String tmp = videoList[i];
        videoList[i] = videoList[j];
        videoList[j] = tmp;
      }
    }
  }
}

void drawMenu() {
  tft.startWrite();
  tft.fillScreen(TFT_BLACK);

  tft.fillRect(0, 0, LCD_W, 28, TFT_NAVY);
  tft.setTextColor(TFT_WHITE, TFT_NAVY);
  tft.setTextSize(2);
  tft.setCursor(8, 6);
  tft.print("VIDEO PLAYER");

  tft.setTextSize(1);
  tft.setCursor(LCD_W - 62, 10);
  if (!videoList.empty()) {
    tft.printf("%d / %d", selectedIdx + 1, (int)videoList.size());
  }

  if (videoList.empty()) {
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.setTextSize(2);
    tft.setCursor(32, 100);
    tft.print("No .mjp files found!");
    tft.endWrite();
    return;
  }

  if (selectedIdx < scrollOffset) {
    scrollOffset = selectedIdx;
  } else if (selectedIdx >= scrollOffset + VISIBLE_ROWS) {
    scrollOffset = selectedIdx - VISIBLE_ROWS + 1;
  }

  int startY = 34;
  int rowH = 25;

  for (int row = 0; row < VISIBLE_ROWS; row++) {
    int idx = scrollOffset + row;
    if (idx >= (int)videoList.size()) break;

    int y = startY + row * rowH;
    bool isSelected = (idx == selectedIdx);

    String displayName = videoList[idx];
    if (displayName.startsWith("/")) displayName.remove(0, 1);
    if (displayName.length() > 23) {
      displayName = displayName.substring(0, 20) + "...";
    }

    if (isSelected) {
      tft.fillRoundRect(6, y, LCD_W - 12, rowH - 2, 4, TFT_DARKGREEN);
      tft.drawRoundRect(6, y, LCD_W - 12, rowH - 2, 4, TFT_GREEN);
      tft.setTextColor(TFT_WHITE, TFT_DARKGREEN);
      tft.setTextSize(2);
      tft.setCursor(14, y + 4);
      tft.printf("> %s", displayName.c_str());
    } else {
      tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
      tft.setTextSize(2);
      tft.setCursor(14, y + 4);
      tft.printf("  %s", displayName.c_str());
    }
  }

  tft.fillRect(0, LCD_H - 20, LCD_W, 20, 0x18E3);
  tft.setTextColor(TFT_CYAN, 0x18E3);
  tft.setTextSize(1);
  tft.setCursor(8, LCD_H - 14);
  tft.print("BOOT Short: Play/Menu   |   BOOT Long: Next Video");

  tft.endWrite();
}

bool ensureFrameBuffers(size_t requiredBytes) {
  for (int i = 0; i < 2; i++) {
    if (frameBuf[i] && frameBufCap[i] >= requiredBytes) {
      memset(frameBuf[i], 0, requiredBytes);
      continue;
    }
    if (frameBuf[i]) {
      free(frameBuf[i]);
      frameBuf[i] = nullptr;
      frameBufCap[i] = 0;
    }
    frameBuf[i] = (uint16_t *)heap_caps_malloc(requiredBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!frameBuf[i]) {
      frameBuf[i] = (uint16_t *)ps_malloc(requiredBytes);
    }
    if (!frameBuf[i]) return false;
    frameBufCap[i] = requiredBytes;
    memset(frameBuf[i], 0, requiredBytes);
  }
  return true;
}

void resetFrameQueues() {
  xQueueReset(readyFrameQueue);
  xQueueReset(freeFrameQueue);
  int idx0 = 0, idx1 = 1;
  xQueueSend(freeFrameQueue, &idx0, 0);
  xQueueSend(freeFrameQueue, &idx1, 0);
}

void stopPlayback() {
  if (!playbackActive && currentState == STATE_MENU) return;

  stopRequested = true;
  playbackActive = false;

  uint32_t waitStart = millis();
  while ((!sdReaderStopped || !decoderStopped || !displayStopped) && (millis() - waitStart < 1000)) {
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  ringHead = 0;
  ringTail = 0;
  totalAudioBytesPlayed = 0;
  if (txChan) {
    i2s_channel_disable(txChan);
    i2s_channel_enable(txChan);
  }

  if (mediaFile) {
    mediaFile.close();
  }

  resetStreamBuffers();
  resetFrameQueues();
  stopRequested = false;
  currentState = STATE_MENU;
  drawMenu();
}

bool startVideoPlayback(int index) {
  if (videoList.empty()) return false;
  if (index < 0 || index >= (int)videoList.size()) index = 0;
  selectedIdx = index;

  if (playbackActive) {
    stopPlayback();
  }

  const String &path = videoList[selectedIdx];

  mediaFile = SD.open(path.c_str(), FILE_READ);
  if (!mediaFile) {
    Serial.printf("Failed to open %s\n", path.c_str());
    drawMenu();
    return false;
  }

  Mjp2Header hdr;
  if (mediaFile.read((uint8_t *)&hdr, sizeof(hdr)) != sizeof(hdr) || memcmp(hdr.magic, "MJP2", 4) != 0 || hdr.width == 0 || hdr.height == 0) {
    Serial.println("Invalid MJP2 file header!");
    mediaFile.close();
    drawMenu();
    return false;
  }

  vidW = hdr.width;
  vidH = hdr.height;
  targetFps = hdr.fps > 0 ? hdr.fps : FIXED_PLAYBACK_FPS;
  framePeriodUs = 1000000UL / targetFps;
  audioSampleRate = hdr.sampleRate > 0 ? hdr.sampleRate : 22050;

  totalAudioBytesPlayed = 0;
  bytesPerVideoFrame = ((double)audioSampleRate * 2.0) / (double)targetFps;

  drawXOffset = max(0, ((int)LCD_W - (int)vidW) / 2);
  drawYOffset = ((int)LCD_H - (int)vidH) / 2;

  size_t bufBytes = (size_t)vidW * (size_t)vidH * sizeof(uint16_t);
  if (!ensureFrameBuffers(bufBytes)) {
    Serial.println("Failed to allocate frame buffers!");
    mediaFile.close();
    drawMenu();
    return false;
  }

  ringHead = 0;
  ringTail = 0;
  resetStreamBuffers();
  resetFrameQueues();

  setupOrUpdateI2S(audioSampleRate);

  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextSize(2);
  tft.setCursor(92, 110);
  tft.print("Buffering...");

  stopRequested = false;
  currentState = STATE_PLAYING;
  playbackActive = true;
  return true;
}

void sdReaderTask(void *pvParameters) {
  for (;;) {
    if (!playbackActive || stopRequested) {
      sdReaderStopped = true;
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    sdReaderStopped = false;

    int bufIdx = -1;
    if (xQueueReceive(emptyStreamQueue, &bufIdx, pdMS_TO_TICKS(20)) != pdTRUE) {
      continue;
    }
    if (!playbackActive || stopRequested) {
      xQueueSend(emptyStreamQueue, &bufIdx, 0);
      continue;
    }

    size_t filled = 0;
    bool hitEof = false;

    while (filled < STREAM_BUF_BYTES && playbackActive && !stopRequested) {
      size_t toRead = min(SD_READ_CHUNK_BYTES, STREAM_BUF_BYTES - filled);
      size_t got = mediaFile.read(sdDmaBounce, toRead);
      if (got == 0) {
        mediaFile.seek(sizeof(Mjp2Header));
        hitEof = true;
        break;
      }
      memcpy(streamBuf[bufIdx] + filled, sdDmaBounce, got);
      filled += got;
      vTaskDelay(1);
    }

    if (!playbackActive || stopRequested) {
      xQueueSend(emptyStreamQueue, &bufIdx, 0);
      continue;
    }

    streamBufLen[bufIdx] = filled;
    streamBufEof[bufIdx] = hitEof;
    xQueueSend(fullStreamQueue, &bufIdx, portMAX_DELAY);
  }
}

void audioTask(void *pvParameters) {
  uint8_t *outChunk = (uint8_t *)heap_caps_malloc(2048, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  for (;;) {
    if (!playbackActive || !txChan || !outChunk) {
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }

    size_t got = ringPop(outChunk, 2048);
    if (got > 0) {
      size_t written = 0;
      i2s_channel_write(txChan, outChunk, got, &written, portMAX_DELAY);
      totalAudioBytesPlayed += written;
    } else {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
  }
}

void decoderTask(void *pvParameters) {
  uint32_t videoFrameIdx = 0;

  for (;;) {
    if (!playbackActive || stopRequested) {
      decoderStopped = true;
      videoFrameIdx = 0;
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    decoderStopped = false;

    while (ringFree() < MAX_AUDIO_PACKET && playbackActive && !stopRequested) {
      vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (!playbackActive || stopRequested) continue;

    uint32_t expectedFrame = (uint32_t)(totalAudioBytesPlayed / bytesPerVideoFrame);

    if (videoFrameIdx > expectedFrame + 1) {
      vTaskDelay(1);
      continue;
    }

    uint32_t pktHdr[2] = { 0, 0 };
    if (streamRead(pktHdr, sizeof(pktHdr)) != sizeof(pktHdr) || pktHdr[0] == 0 || pktHdr[0] > MAX_JPEG_BYTES || pktHdr[1] > MAX_AUDIO_PACKET) {
      ringHead = ringTail = 0;
      totalAudioBytesPlayed = 0;
      videoFrameIdx = 0;
      vTaskDelay(1);
      continue;
    }

    bool skipFrame = (videoFrameIdx + 2 < expectedFrame);

    if (skipFrame) {
      streamSkip(pktHdr[0]);
      if (pktHdr[1] > 0 && streamRead(audioReadBuf, pktHdr[1]) == pktHdr[1]) {
        ringPush(audioReadBuf, pktHdr[1]);
      }
      videoFrameIdx++;
      vTaskDelay(1);
      continue;
    }

    int bufIdx = -1;
    if (xQueueReceive(freeFrameQueue, &bufIdx, pdMS_TO_TICKS(25)) != pdTRUE) {
      continue;
    }
    if (!playbackActive || stopRequested) {
      xQueueSend(freeFrameQueue, &bufIdx, 0);
      continue;
    }

    if (streamRead(mjpegBuf, pktHdr[0]) != pktHdr[0]) {
      ringHead = ringTail = 0;
      totalAudioBytesPlayed = 0;
      videoFrameIdx = 0;
      xQueueSend(freeFrameQueue, &bufIdx, 0);
      vTaskDelay(1);
      continue;
    }

    if (pktHdr[1] > 0 && streamRead(audioReadBuf, pktHdr[1]) == pktHdr[1]) {
      ringPush(audioReadBuf, pktHdr[1]);
    }

    activeDecodeTarget = frameBuf[bufIdx];
    TJpgDec.drawJpg(0, 0, mjpegBuf, pktHdr[0]);
    videoFrameIdx++;

    if (playbackActive && !stopRequested) {
      xQueueSend(readyFrameQueue, &bufIdx, portMAX_DELAY);
    } else {
      xQueueSend(freeFrameQueue, &bufIdx, 0);
    }
    vTaskDelay(1);
  }
}

void displayTask(void *pvParameters) {
  for (;;) {
    if (!playbackActive || stopRequested) {
      displayStopped = true;
      vTaskDelay(pdMS_TO_TICKS(10));
      continue;
    }
    displayStopped = false;

    int bufIdx = -1;
    if (xQueueReceive(readyFrameQueue, &bufIdx, pdMS_TO_TICKS(25)) == pdTRUE) {
      if (!playbackActive || stopRequested) {
        xQueueSend(freeFrameQueue, &bufIdx, 0);
        continue;
      }

      int targetW = min((int)vidW, LCD_W);
      int srcY = 0;
      int dstY = drawYOffset;
      int copyH = (int)vidH;

      if (dstY < 0) {
        srcY = -dstY;
        copyH -= srcY;
        dstY = 0;
      }
      if (dstY + copyH > LCD_H) {
        copyH = LCD_H - dstY;
      }

      if (copyH > 0 && targetW > 0) {
        uint16_t *activeFramePtr = &frameBuf[bufIdx][srcY * vidW];
        tft.pushImage(drawXOffset, dstY, targetW, copyH, activeFramePtr);
      }
      xQueueSend(freeFrameQueue, &bufIdx, 0);
    }
  }
}

void handleBootButton() {
  static bool lastRawState = HIGH;
  static bool debouncedState = HIGH;
  static uint32_t lastDebounceTime = 0;
  static uint32_t pressStartTime = 0;
  static bool longPressHandled = false;

  bool raw = digitalRead(BOOT_BTN_PIN);
  uint32_t now = millis();

  if (raw != lastRawState) {
    lastDebounceTime = now;
    lastRawState = raw;
  }

  if ((now - lastDebounceTime) >= DEBOUNCE_MS) {
    if (raw != debouncedState) {
      debouncedState = raw;

      if (debouncedState == LOW) {
        pressStartTime = now;
        longPressHandled = false;
      } else {
        if (!longPressHandled) {
          if (currentState == STATE_MENU) {
            if (!videoList.empty()) {
              startVideoPlayback(selectedIdx);
            }
          } else if (currentState == STATE_PLAYING) {
            stopPlayback();
          }
        }
      }
    }
  }

  if (debouncedState == LOW && !longPressHandled && (now - pressStartTime) >= LONG_PRESS_MS) {
    longPressHandled = true;
    if (!videoList.empty()) {
      selectedIdx = (selectedIdx + 1) % (int)videoList.size();
      if (currentState == STATE_MENU) {
        drawMenu();
      } else if (currentState == STATE_PLAYING) {
        startVideoPlayback(selectedIdx);
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);

  pinMode(BOOT_BTN_PIN, INPUT_PULLUP);

  tft.init();
  tft.setRotation(1);
  tft.fillScreen(TFT_BLACK);

  TJpgDec.setJpgScale(1);
  TJpgDec.setSwapBytes(true);
  TJpgDec.setCallback(tjpgOutputCallback);

  sdSpi.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, sdSpi, 20000000)) {
    Serial.println("SD card mount failed!");
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.setTextSize(2);
    tft.setCursor(20, 100);
    tft.print("SD Card Mount Failed!");
    while (true) delay(1000);
  }

  streamBuf[0] = (uint8_t *)heap_caps_malloc(STREAM_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  streamBuf[1] = (uint8_t *)heap_caps_malloc(STREAM_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  sdDmaBounce = (uint8_t *)heap_caps_malloc(SD_READ_CHUNK_BYTES, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

  mjpegBuf = (uint8_t *)heap_caps_malloc(MAX_JPEG_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!mjpegBuf) mjpegBuf = (uint8_t *)ps_malloc(MAX_JPEG_BYTES);

  audioReadBuf = (uint8_t *)heap_caps_malloc(MAX_AUDIO_PACKET, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!audioReadBuf) audioReadBuf = (uint8_t *)ps_malloc(MAX_AUDIO_PACKET);

  audioRing = (uint8_t *)heap_caps_malloc(AUDIO_RING_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!audioRing) audioRing = (uint8_t *)ps_malloc(AUDIO_RING_BYTES);

  emptyStreamQueue = xQueueCreate(2, sizeof(int));
  fullStreamQueue = xQueueCreate(2, sizeof(int));
  readyFrameQueue = xQueueCreate(2, sizeof(int));
  freeFrameQueue = xQueueCreate(2, sizeof(int));

  if (!streamBuf[0] || !streamBuf[1] || !sdDmaBounce || !mjpegBuf || !audioReadBuf || !audioRing || !emptyStreamQueue || !fullStreamQueue || !readyFrameQueue || !freeFrameQueue) {
    Serial.println("Buffer/Queue allocation failed!");
    while (true) delay(1000);
  }

  scanVideosOnSD();
  drawMenu();

  xTaskCreatePinnedToCore(sdReaderTask, "SdReaderTask", 8192, nullptr, 1, nullptr, 1);
  xTaskCreatePinnedToCore(audioTask, "AudioTask", 8192, nullptr, 3, nullptr, 0);
  xTaskCreatePinnedToCore(decoderTask, "DecoderTask", 16384, nullptr, 2, nullptr, 0);
  xTaskCreatePinnedToCore(displayTask, "DisplayTask", 8192, nullptr, 2, nullptr, 1);
}

void loop() {
  handleBootButton();
  vTaskDelay(pdMS_TO_TICKS(10));
}
