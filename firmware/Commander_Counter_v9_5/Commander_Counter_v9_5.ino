
/*
  Commander Counter v9.5 BETA
  ------------------------------------
  Target: DIYmalls JC2432W328C / "CYD" style ESP32 2.8" capacitive touch display

  Major v9 changes:
  - Startup HOME page every boot
  - 1-6 players
  - Dedicated SOLO mode for 1 player
  - Device profile: name + color + brightness
  - 3 saved pods
  - ESP-NOW create/join lobby
  - Saved-pod quick connect
  - Device identity based on ESP32 eFuse MAC
  - Player names are configurable on each device.
  - Removes duplicate-player ownership problem entirely
  - Reduced flicker by redrawing only when something actually changes
  - Brightness control saved in settings
  - Resume unfinished game from HOME
  - New Game stays behind confirmation
  - Software sleep removed; physical power switch is expected

  Notes:
  - This is a BETA branch because the UX/network model is substantially different
    from v7/v8. Flash the same .ino to every counter.
*/

#include <Arduino.h>
#include <LovyanGFX.hpp>
#include <Wire.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// ============================================================
// HARDWARE
// ============================================================

#define TOUCH_SDA       33
#define TOUCH_SCL       32
#define TOUCH_RST       25
#define TOUCH_ADDR      0x15
#define BACKLIGHT_PIN   27

const uint8_t ESPNOW_CHANNEL = 1;

// ============================================================
// DISPLAY
// ============================================================

class CommanderDisplay : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 panel;
  lgfx::Bus_SPI bus;

public:
  CommanderDisplay() {
    {
      auto cfg = bus.config();
      cfg.spi_host = VSPI_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 27000000;
      cfg.freq_read = 16000000;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = -1;
      cfg.pin_dc   = 2;
      bus.config(cfg);
      panel.setBus(&bus);
    }

    {
      auto cfg = panel.config();
      cfg.pin_cs = 15;
      cfg.pin_rst = -1;
      cfg.panel_width  = 240;
      cfg.panel_height = 320;
      cfg.readable = false;
      cfg.invert = false;
      cfg.rgb_order = false;
      panel.config(cfg);
    }

    setPanel(&panel);
  }
};

CommanderDisplay display;
Preferences prefs;

// ============================================================
// CONSTANTS
// ============================================================

const int SAVE_VERSION = 9;
const int MAX_PLAYERS = 6;
const int MAX_PODS = 3;
const int NAME_LEN = 13;       // 12 chars + null
const int POD_NAME_LEN = 13;
const int MAX_DISCOVERED_GAMES = 3;

const unsigned long HOLD_DELAY_MS = 500;
const unsigned long HOLD_REPEAT_MS = 120;
const unsigned long LIFE_POPUP_MS = 3000;
const unsigned long HEARTBEAT_MS = 1200;
const unsigned long PEER_TIMEOUT_MS = 6000;
const unsigned long HOST_BEACON_MS = 900;
const unsigned long DISCOVERY_TIMEOUT_MS = 5000;

const uint32_t NET_MAGIC = 0x434D4439; // CMD9
const uint8_t NET_PROTOCOL = 1;

// ============================================================
// COLORS
// ============================================================

const int COLOR_COUNT = 10;

const uint16_t palette[COLOR_COUNT] = {
  0xF800, // red
  0x001F, // blue
  0x07E0, // green
  0x895C, // violet
  0xFB56, // pink
  0xFD20, // orange
  0x07FF, // cyan
  0xFFE0, // yellow
  0xFFFF, // white
  0x0410  // teal-ish
};

const char* paletteNames[COLOR_COUNT] = {
  "RED", "BLUE", "GREEN", "VIOLET", "PINK",
  "ORANGE", "CYAN", "YELLOW", "WHITE", "TEAL"
};

// ============================================================
// PROFILE / POD / GAME STRUCTURES
// ============================================================

struct DeviceProfile {
  char name[NAME_LEN];
  uint8_t colorIndex;
  uint8_t brightness; // 10-100
};

struct SavedPod {
  bool valid;
  uint32_t podId;
  char name[POD_NAME_LEN];
  uint8_t memberCount;
  uint32_t memberDeviceId[MAX_PLAYERS];
  char memberName[MAX_PLAYERS][NAME_LEN];
  uint8_t memberColor[MAX_PLAYERS];
};

struct PlayerState {
  bool occupied;
  bool connected;
  uint32_t deviceId;
  char name[NAME_LEN];
  uint8_t colorIndex;

  int16_t life;
  uint8_t poison;
  uint8_t tax;
  uint8_t commanderReceived[MAX_PLAYERS];

  unsigned long lastSeen;
};

DeviceProfile profile;
SavedPod pods[MAX_PODS];
PlayerState players[MAX_PLAYERS];

uint32_t myDeviceId = 0;
int mySlot = -1;

bool gameActive = false;
bool gameStarted = false;
bool soloMode = false;
bool isHost = false;

uint32_t sessionId = 0;
uint32_t activePodId = 0;
uint8_t targetPlayerCount = 0;

// ============================================================
// PAGE IDS
// ============================================================

enum PageId {
  PAGE_HOME = 0,
  PAGE_PLAYER_COUNT,
  PAGE_MULTIPLAYER_CHOICE,
  PAGE_CREATE_LOBBY,
  PAGE_JOIN_BROWSER,
  PAGE_GAME,
  PAGE_COMMANDER,
  PAGE_POISON,
  PAGE_TAX,
  PAGE_MENU,
  PAGE_NEW_GAME_CONFIRM,
  PAGE_SETTINGS,
  PAGE_SETTINGS_NAME,
  PAGE_SETTINGS_COLOR,
  PAGE_SETTINGS_BRIGHTNESS,
  PAGE_PODS,
  PAGE_POD_DELETE_CONFIRM,
  PAGE_ABOUT,
  PAGE_FACTORY_RESET_CONFIRM,
  PAGE_ELIMINATED
};

int page = PAGE_HOME;
int selectedPlayer = -1;
int selectedPod = -1;
int settingsReturnPage = PAGE_HOME;

// ============================================================
// TOUCH / HOLD / POPUP
// ============================================================

bool fingerWasDown = false;
int holdAction = 0;
const int HOLD_NONE = 0;
const int HOLD_LIFE_MINUS = 1;
const int HOLD_LIFE_PLUS = 2;

unsigned long holdStartedAt = 0;
unsigned long lastHoldRepeatAt = 0;
bool changedDuringPress = false;

bool lifePopupActive = false;
int lifePopupDelta = 0;
unsigned long lifePopupUntil = 0;

// ============================================================
// ON-SCREEN NAME EDITOR
// ============================================================

char editBuffer[NAME_LEN] = {0};
bool editingPodName = false;

// ============================================================
// DISCOVERY
// ============================================================

struct DiscoveredGame {
  bool valid;
  uint32_t sessionId;
  uint32_t hostDeviceId;
  uint32_t podId;
  uint8_t targetCount;
  uint8_t joinedCount;
  char hostName[NAME_LEN];
  unsigned long lastSeen;
};

DiscoveredGame discovered[MAX_DISCOVERED_GAMES];
bool discoveryChanged = false;

// ============================================================
// NETWORK PACKETS
// ============================================================

enum NetType : uint8_t {
  MSG_HOST_BEACON = 1,
  MSG_JOIN_REQUEST = 2,
  MSG_ROSTER = 3,
  MSG_STATE = 4,
  MSG_START = 5,
  MSG_LEAVE = 6,
  MSG_RESET = 7,
  MSG_POD_SAVE = 8
};

struct __attribute__((packed)) NetPacket {
  uint32_t magic;
  uint8_t protocol;
  uint8_t type;

  uint32_t senderDeviceId;
  uint32_t subjectDeviceId; // player/device this packet row refers to
  uint32_t sessionId;
  uint32_t podId;

  uint8_t targetCount;
  uint8_t joinedCount;
  int8_t slot;

  char name[NAME_LEN];
  uint8_t colorIndex;

  int16_t life;
  uint8_t poison;
  uint8_t tax;
  uint8_t commanderReceived[MAX_PLAYERS];

  uint8_t gameStarted;
};

struct __attribute__((packed)) PodPacket {
  uint32_t magic;
  uint8_t protocol;
  uint8_t type;

  uint32_t senderDeviceId;
  uint32_t sessionId;

  SavedPod pod;
};

QueueHandle_t rxQueue = nullptr;
QueueHandle_t podRxQueue = nullptr;
bool espNowReady = false;

uint8_t broadcastAddress[6] = {
  0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

unsigned long lastHeartbeatAt = 0;
unsigned long lastHostBeaconAt = 0;
unsigned long lastPodSyncAt = 0;

// ============================================================
// FORWARD DECLARATIONS
// ============================================================

void redraw();
void sendMyState();
void sendHostBeacon();
void saveAll();
void goHome();
void startSoloGame();
void leaveCurrentGame();
void beginHostGame(uint8_t count, uint32_t podId);
void drawGameScreen();
int findPodSlotById(uint32_t podId);
bool canRejoinLastGame();
void rejoinLastGame();

// ============================================================
// TOUCH
// ============================================================

bool readTouch(int &x, int &y) {
  Wire.beginTransmission(TOUCH_ADDR);
  Wire.write(0x00);

  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom((uint8_t)TOUCH_ADDR, (uint8_t)7) != 7) return false;

  uint8_t data[7];
  for (int i = 0; i < 7; i++) data[i] = Wire.read();

  if ((data[2] & 0x0F) == 0) return false;

  uint16_t rawX = ((data[3] & 0x0F) << 8) | data[4];
  uint16_t rawY = ((data[5] & 0x0F) << 8) | data[6];

  x = rawY;
  y = 240 - rawX;

  x = constrain(x, 0, 319);
  y = constrain(y, 0, 239);

  return true;
}

// ============================================================
// BASIC UI HELPERS
// ============================================================

bool inside(int x, int y, int bx, int by, int bw, int bh) {
  return x >= bx && x <= bx + bw && y >= by && y <= by + bh;
}

void centeredText(String text, int x, int y, uint16_t color, int size) {
  display.setTextDatum(middle_center);
  display.setTextColor(color);
  display.setTextSize(size);
  display.drawString(text, x, y);
}

void leftText(String text, int x, int y, uint16_t color, int size) {
  display.setTextDatum(middle_left);
  display.setTextColor(color);
  display.setTextSize(size);
  display.drawString(text, x, y);
}

void drawButton(
  int x,
  int y,
  int w,
  int h,
  String text,
  uint16_t color,
  int textSize = 2,
  bool filled = false
) {
  if (filled) {
    display.fillRoundRect(x, y, w, h, 7, color);
    display.drawRoundRect(x, y, w, h, 7, TFT_WHITE);
    centeredText(text, x + w/2, y + h/2, TFT_BLACK, textSize);
  } else {
    display.fillRoundRect(x, y, w, h, 7, TFT_BLACK);
    display.drawRoundRect(x, y, w, h, 7, color);
    display.drawRoundRect(x+1, y+1, w-2, h-2, 6, color);
    centeredText(text, x + w/2, y + h/2, color, textSize);
  }
}

uint16_t colorForIndex(uint8_t idx) {
  if (idx >= COLOR_COUNT) idx = 0;
  return palette[idx];
}

String shortName(const char* name, int maxChars) {
  String s(name);
  if ((int)s.length() <= maxChars) return s;
  return s.substring(0, maxChars);
}

// ============================================================
// BRIGHTNESS
// ============================================================

void setBrightness(uint8_t percent) {
  percent = constrain(percent, 10, 100);
  profile.brightness = percent;

  uint32_t duty = map(percent, 0, 100, 0, 255);

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  static bool attached = false;
  if (!attached) {
    ledcAttach(BACKLIGHT_PIN, 25000, 8);
    attached = true;
  }
  ledcWrite(BACKLIGHT_PIN, duty);
#else
  static bool attached = false;
  if (!attached) {
    ledcSetup(0, 25000, 8);
    ledcAttachPin(BACKLIGHT_PIN, 0);
    attached = true;
  }
  ledcWrite(0, duty);
#endif
}

// ============================================================
// SAVE / LOAD
// ============================================================

void setDefaultProfile() {
  memset(&profile, 0, sizeof(profile));
  strncpy(profile.name, "PLAYER", NAME_LEN-1);
  profile.colorIndex = 0;
  profile.brightness = 80;
}

void clearPod(SavedPod &pod) {
  memset(&pod, 0, sizeof(pod));
  pod.valid = false;
}

void clearAllPods() {
  for (int i = 0; i < MAX_PODS; i++) clearPod(pods[i]);
}

void clearPlayer(PlayerState &p) {
  memset(&p, 0, sizeof(p));
  p.life = 40;
}

void clearRoster() {
  for (int i = 0; i < MAX_PLAYERS; i++) clearPlayer(players[i]);
  mySlot = -1;
}

void resetGameTotals() {
  for (int i = 0; i < MAX_PLAYERS; i++) {
    if (!players[i].occupied) continue;

    players[i].life = 40;
    players[i].poison = 0;
    players[i].tax = 0;

    for (int j = 0; j < MAX_PLAYERS; j++) {
      players[i].commanderReceived[j] = 0;
    }
  }

  lifePopupActive = false;
  lifePopupDelta = 0;
}

void saveGameSnapshot() {
  prefs.putBool("gactive", gameActive);
  prefs.putBool("gstarted", gameStarted);
  prefs.putBool("gsolo", soloMode);
  prefs.putBool("ghost", isHost);
  prefs.putUInt("sid", sessionId);
  prefs.putUInt("podid", activePodId);
  prefs.putUChar("target", targetPlayerCount);
  prefs.putInt("myslot", mySlot);
  prefs.putBytes("roster", players, sizeof(players));
}

void loadGameSnapshot() {
  gameActive = prefs.getBool("gactive", false);
  gameStarted = prefs.getBool("gstarted", false);
  soloMode = prefs.getBool("gsolo", false);
  isHost = prefs.getBool("ghost", false);
  sessionId = prefs.getUInt("sid", 0);
  activePodId = prefs.getUInt("podid", 0);
  targetPlayerCount = prefs.getUChar("target", 0);
  mySlot = prefs.getInt("myslot", -1);

  size_t n = prefs.getBytesLength("roster");
  if (n == sizeof(players)) {
    prefs.getBytes("roster", players, sizeof(players));
    for (int i = 0; i < MAX_PLAYERS; i++) players[i].lastSeen = 0;
  } else {
    clearRoster();
  }

  if (mySlot < -1 || mySlot >= MAX_PLAYERS) mySlot = -1;
}

void saveAll() {
  prefs.putInt("ver", SAVE_VERSION);
  prefs.putBytes("profile", &profile, sizeof(profile));
  prefs.putBytes("pods", pods, sizeof(pods));
  saveGameSnapshot();
}

void initializeFreshSave() {
  setDefaultProfile();
  clearAllPods();
  clearRoster();

  gameActive = false;
  gameStarted = false;
  soloMode = false;
  isHost = false;
  sessionId = 0;
  activePodId = 0;
  targetPlayerCount = 0;
  mySlot = -1;

  saveAll();
}

void loadAll() {
  if (prefs.getInt("ver", -1) != SAVE_VERSION) {
    initializeFreshSave();
    return;
  }

  if (prefs.getBytesLength("profile") == sizeof(profile)) {
    prefs.getBytes("profile", &profile, sizeof(profile));
  } else {
    setDefaultProfile();
  }

  if (prefs.getBytesLength("pods") == sizeof(pods)) {
    prefs.getBytes("pods", pods, sizeof(pods));
  } else {
    clearAllPods();
  }

  if (profile.name[0] == '\0') strncpy(profile.name, "PLAYER", NAME_LEN-1);
  if (profile.colorIndex >= COLOR_COUNT) profile.colorIndex = 0;
  profile.brightness = constrain(profile.brightness, 10, 100);

  loadGameSnapshot();
}

// ============================================================
// DEVICE ID
// ============================================================

uint32_t makeDeviceId() {
  uint64_t mac = ESP.getEfuseMac();
  uint32_t id = (uint32_t)(mac ^ (mac >> 32));
  if (id == 0) id = 1;
  return id;
}

uint32_t makeSessionId() {
  uint32_t t = (uint32_t)micros();
  uint32_t x = myDeviceId ^ t ^ 0x9E3779B9;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  if (x == 0) x = 1;
  return x;
}

uint32_t makePodId() {
  uint32_t x = makeSessionId() ^ millis() ^ 0xA5A55A5A;
  if (x == 0) x = 1;
  return x;
}

// ============================================================
// GAME HELPERS
// ============================================================

int occupiedCount() {
  int c = 0;
  for (int i = 0; i < MAX_PLAYERS; i++) {
    if (players[i].occupied) c++;
  }
  return c;
}

int connectedCount() {
  int c = 0;
  unsigned long now = millis();

  for (int i = 0; i < MAX_PLAYERS; i++) {
    if (!players[i].occupied) continue;

    if (players[i].deviceId == myDeviceId) {
      c++;
      continue;
    }

    if (players[i].connected &&
        players[i].lastSeen != 0 &&
        now - players[i].lastSeen < PEER_TIMEOUT_MS) {
      c++;
    }
  }

  return c;
}

int slotForDevice(uint32_t deviceId) {
  for (int i = 0; i < MAX_PLAYERS; i++) {
    if (players[i].occupied && players[i].deviceId == deviceId) return i;
  }
  return -1;
}

int firstFreeSlot() {
  for (int i = 0; i < targetPlayerCount && i < MAX_PLAYERS; i++) {
    if (!players[i].occupied) return i;
  }
  return -1;
}

bool deviceAllowedInActivePod(uint32_t deviceId) {
  if (activePodId == 0) return true;

  int podSlot = findPodSlotById(activePodId);
  if (podSlot < 0) return true;

  for (int i = 0; i < pods[podSlot].memberCount && i < MAX_PLAYERS; i++) {
    if (pods[podSlot].memberDeviceId[i] == deviceId) return true;
  }

  return false;
}

void fillLocalPlayer(int slot) {
  if (slot < 0 || slot >= MAX_PLAYERS) return;

  PlayerState &p = players[slot];
  clearPlayer(p);

  p.occupied = true;
  p.connected = true;
  p.deviceId = myDeviceId;
  strncpy(p.name, profile.name, NAME_LEN-1);
  p.colorIndex = profile.colorIndex;
  p.life = 40;
  p.poison = 0;
  p.tax = 0;
  p.lastSeen = millis();

  mySlot = slot;
}

bool myPlayerEliminated() {
  if (mySlot < 0 || mySlot >= MAX_PLAYERS) return false;

  PlayerState &me = players[mySlot];

  if (me.life <= 0) return true;
  if (me.poison >= 10) return true;

  for (int d = 0; d < targetPlayerCount; d++) {
    if (d == mySlot) continue;
    if (me.commanderReceived[d] >= 21) return true;
  }

  return false;
}

String eliminationReason() {
  if (mySlot < 0) return "";

  PlayerState &me = players[mySlot];

  if (me.life <= 0) return "0 LIFE";
  if (me.poison >= 10) return "10 POISON";

  for (int d = 0; d < targetPlayerCount; d++) {
    if (d == mySlot) continue;
    if (me.commanderReceived[d] >= 21) return "21 COMMANDER";
  }

  return "";
}

void reviveMe() {
  if (mySlot < 0) return;

  PlayerState &me = players[mySlot];

  if (me.life <= 0) me.life = 1;
  if (me.poison >= 10) me.poison = 9;

  for (int d = 0; d < targetPlayerCount; d++) {
    if (d == mySlot) continue;
    if (me.commanderReceived[d] >= 21) me.commanderReceived[d] = 20;
  }

  saveAll();
  sendMyState();
}

// ============================================================
// ESP-NOW HELPERS
// ============================================================

void sendRaw(const void* data, size_t len) {
  if (!espNowReady) return;
  esp_now_send(broadcastAddress, (const uint8_t*)data, len);
}

void fillPacketBase(NetPacket &p, uint8_t type) {
  memset(&p, 0, sizeof(p));

  p.magic = NET_MAGIC;
  p.protocol = NET_PROTOCOL;
  p.type = type;
  p.senderDeviceId = myDeviceId;
  p.subjectDeviceId = myDeviceId;
  p.sessionId = sessionId;
  p.podId = activePodId;
  p.targetCount = targetPlayerCount;
  p.joinedCount = occupiedCount();
  p.slot = mySlot;
  strncpy(p.name, profile.name, NAME_LEN-1);
  p.colorIndex = profile.colorIndex;
  p.gameStarted = gameStarted ? 1 : 0;
}

void sendHostBeacon() {
  if (!isHost || !gameActive || soloMode) return;

  NetPacket p;
  fillPacketBase(p, MSG_HOST_BEACON);
  sendRaw(&p, sizeof(p));
}

void sendJoinRequest(uint32_t wantedSessionId) {
  NetPacket p;
  uint32_t oldSession = sessionId;
  sessionId = wantedSessionId;
  fillPacketBase(p, MSG_JOIN_REQUEST);
  sessionId = oldSession;

  p.sessionId = wantedSessionId;
  p.subjectDeviceId = myDeviceId;
  p.slot = -1;
  sendRaw(&p, sizeof(p));
}

void sendRosterSlot(int slot) {
  if (!isHost || slot < 0 || slot >= MAX_PLAYERS) return;
  if (!players[slot].occupied) return;

  NetPacket p;
  fillPacketBase(p, MSG_ROSTER);

  p.slot = slot;
  p.subjectDeviceId = players[slot].deviceId;
  strncpy(p.name, players[slot].name, NAME_LEN-1);
  p.colorIndex = players[slot].colorIndex;
  p.life = players[slot].life;
  p.poison = players[slot].poison;
  p.tax = players[slot].tax;

  for (int i = 0; i < MAX_PLAYERS; i++) {
    p.commanderReceived[i] = players[slot].commanderReceived[i];
  }

  sendRaw(&p, sizeof(p));
}

void sendFullRoster() {
  if (!isHost) return;

  for (int i = 0; i < targetPlayerCount; i++) {
    if (players[i].occupied) {
      sendRosterSlot(i);
      delay(8);
    }
  }
}

void sendMyState() {
  if (!gameActive || soloMode) return;
  if (mySlot < 0 || mySlot >= MAX_PLAYERS) return;

  NetPacket p;
  fillPacketBase(p, MSG_STATE);

  PlayerState &me = players[mySlot];

  p.slot = mySlot;
  p.subjectDeviceId = myDeviceId;
  p.life = me.life;
  p.poison = me.poison;
  p.tax = me.tax;

  for (int i = 0; i < MAX_PLAYERS; i++) {
    p.commanderReceived[i] = me.commanderReceived[i];
  }

  sendRaw(&p, sizeof(p));
}

void sendStartGame() {
  if (!isHost) return;

  gameStarted = true;
  NetPacket p;
  fillPacketBase(p, MSG_START);
  sendRaw(&p, sizeof(p));

  saveAll();
}

void sendLeave() {
  if (!gameActive || soloMode) return;

  NetPacket p;
  fillPacketBase(p, MSG_LEAVE);
  sendRaw(&p, sizeof(p));
}

void sendReset() {
  if (!gameActive || soloMode) return;

  NetPacket p;
  fillPacketBase(p, MSG_RESET);
  sendRaw(&p, sizeof(p));
}

void sendPodToGroup(const SavedPod &pod) {
  if (!gameActive || soloMode) return;

  PodPacket p;
  memset(&p, 0, sizeof(p));

  p.magic = NET_MAGIC;
  p.protocol = NET_PROTOCOL;
  p.type = MSG_POD_SAVE;
  p.senderDeviceId = myDeviceId;
  p.sessionId = sessionId;
  p.pod = pod;

  // ESP-NOW is connectionless. Send a few copies so one missed packet
  // does not keep a player from receiving the saved pod.
  for (int i = 0; i < 3; i++) {
    sendRaw(&p, sizeof(p));
    delay(15);
  }
}

// ============================================================
// DISCOVERY
// ============================================================

void clearDiscovery() {
  memset(discovered, 0, sizeof(discovered));
}

void pruneDiscovery() {
  unsigned long now = millis();

  for (int i = 0; i < MAX_DISCOVERED_GAMES; i++) {
    if (discovered[i].valid &&
        now - discovered[i].lastSeen > DISCOVERY_TIMEOUT_MS) {
      discovered[i].valid = false;
      discoveryChanged = true;
    }
  }
}

void rememberHost(const NetPacket &p) {
  if (p.sessionId == 0 || p.senderDeviceId == myDeviceId) return;

  int slot = -1;

  for (int i = 0; i < MAX_DISCOVERED_GAMES; i++) {
    if (discovered[i].valid &&
        discovered[i].sessionId == p.sessionId) {
      slot = i;
      break;
    }
  }

  if (slot < 0) {
    for (int i = 0; i < MAX_DISCOVERED_GAMES; i++) {
      if (!discovered[i].valid) {
        slot = i;
        break;
      }
    }
  }

  if (slot < 0) slot = 0;

  DiscoveredGame &g = discovered[slot];

  bool changed =
    !g.valid ||
    g.sessionId != p.sessionId ||
    g.hostDeviceId != p.senderDeviceId ||
    g.podId != p.podId ||
    g.targetCount != p.targetCount ||
    g.joinedCount != p.joinedCount ||
    strncmp(g.hostName, p.name, NAME_LEN) != 0;

  g.valid = true;
  g.sessionId = p.sessionId;
  g.hostDeviceId = p.senderDeviceId;
  g.podId = p.podId;
  g.targetCount = p.targetCount;
  g.joinedCount = p.joinedCount;
  strncpy(g.hostName, p.name, NAME_LEN-1);
  g.hostName[NAME_LEN-1] = '\0';
  g.lastSeen = millis();

  if (changed) discoveryChanged = true;

  // Saved-pod auto join:
  // If we're sitting on HOME and a matching saved pod beacon appears,
  // join it automatically.
  if (page == PAGE_HOME && !gameActive && p.podId != 0) {
    for (int i = 0; i < MAX_PODS; i++) {
      if (pods[i].valid && pods[i].podId == p.podId) {
        sessionId = p.sessionId;
        activePodId = p.podId;
        targetPlayerCount = p.targetCount;
        isHost = false;
        soloMode = false;
        gameActive = true;
        gameStarted = false;
        clearRoster();
        sendJoinRequest(p.sessionId);
        page = PAGE_CREATE_LOBBY;
        saveAll();
        redraw();
        break;
      }
    }
  }
}

// ============================================================
// NETWORK RECEIVE CALLBACK
// ============================================================

#if ESP_ARDUINO_VERSION_MAJOR >= 3
void onDataRecv(
  const esp_now_recv_info_t *info,
  const uint8_t *data,
  int len
) {
#else
void onDataRecv(
  const uint8_t *mac,
  const uint8_t *data,
  int len
) {
#endif

  if (len == sizeof(NetPacket)) {
    NetPacket p;
    memcpy(&p, data, sizeof(p));

    if (p.magic != NET_MAGIC || p.protocol != NET_PROTOCOL) return;
    if (rxQueue != nullptr) xQueueSend(rxQueue, &p, 0);
  }
  else if (len == sizeof(PodPacket)) {
    PodPacket p;
    memcpy(&p, data, sizeof(p));

    if (p.magic != NET_MAGIC || p.protocol != NET_PROTOCOL) return;
    if (podRxQueue != nullptr) xQueueSend(podRxQueue, &p, 0);
  }
}

// ============================================================
// ESP-NOW START
// ============================================================

bool initEspNow() {
  if (espNowReady) return true;

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(50);

  esp_wifi_set_channel(ESPNOW_CHANNEL, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW INIT FAILED");
    return false;
  }

  esp_now_register_recv_cb(onDataRecv);

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, broadcastAddress, 6);
  peerInfo.channel = ESPNOW_CHANNEL;
  peerInfo.ifidx = WIFI_IF_STA;
  peerInfo.encrypt = false;

  if (!esp_now_is_peer_exist(broadcastAddress)) {
    if (esp_now_add_peer(&peerInfo) != ESP_OK) {
      Serial.println("ESP-NOW PEER FAILED");
      esp_now_deinit();
      return false;
    }
  }

  espNowReady = true;

  Serial.println("ESP-NOW READY");

  return true;
}

// ============================================================
// NETWORK PROCESSING
// ============================================================

bool remoteStateChanged = false;
bool rosterChanged = false;

void processHostJoinRequest(const NetPacket &p) {
  if (!isHost || !gameActive) return;
  if (p.sessionId != sessionId) return;
  if (!deviceAllowedInActivePod(p.senderDeviceId)) return;

  int existing = slotForDevice(p.senderDeviceId);

  // A device that was already part of this game may rejoin even after
  // START GAME. Its original slot and game state are preserved.
  if (existing >= 0) {
    players[existing].connected = true;
    players[existing].lastSeen = millis();

    sendFullRoster();

    if (activePodId != 0) {
      int podSlot = findPodSlotById(activePodId);
      if (podSlot >= 0) sendPodToGroup(pods[podSlot]);
    }

    if (gameStarted) {
      NetPacket startPacket;
      fillPacketBase(startPacket, MSG_START);
      sendRaw(&startPacket, sizeof(startPacket));
    }

    rosterChanged = true;
    return;
  }

  // Once a game has started, do not let a brand-new device take a seat.
  if (gameStarted) return;

  int freeSlot = firstFreeSlot();
  if (freeSlot < 0) return;

  PlayerState &newPlayer = players[freeSlot];
  clearPlayer(newPlayer);

  newPlayer.occupied = true;
  newPlayer.connected = true;
  newPlayer.deviceId = p.senderDeviceId;
  strncpy(newPlayer.name, p.name, NAME_LEN-1);
  newPlayer.colorIndex = p.colorIndex;
  newPlayer.lastSeen = millis();

  rosterChanged = true;
  saveAll();

  sendFullRoster();
  sendHostBeacon();

  if (activePodId != 0) {
    int podSlot = findPodSlotById(activePodId);
    if (podSlot >= 0) sendPodToGroup(pods[podSlot]);
  }
}

void applyRosterPacket(const NetPacket &p) {
  if (p.sessionId != sessionId) return;
  if (p.slot < 0 || p.slot >= MAX_PLAYERS) return;

  PlayerState &dest = players[p.slot];

  bool changed =
    !dest.occupied ||
    dest.deviceId != p.subjectDeviceId ||
    strncmp(dest.name, p.name, NAME_LEN) != 0 ||
    dest.colorIndex != p.colorIndex;

  dest.occupied = true;
  dest.connected = true;
  dest.deviceId = p.subjectDeviceId;
  strncpy(dest.name, p.name, NAME_LEN-1);
  dest.colorIndex = p.colorIndex;
  dest.life = p.life;
  dest.poison = p.poison;
  dest.tax = p.tax;
  dest.lastSeen = millis();

  for (int i = 0; i < MAX_PLAYERS; i++) {
    dest.commanderReceived[i] = p.commanderReceived[i];
  }

  if (dest.deviceId == myDeviceId) {
    mySlot = p.slot;
  }

  if (changed) rosterChanged = true;
}

void applyStatePacket(const NetPacket &p) {
  if (p.sessionId != sessionId) return;
  if (p.slot < 0 || p.slot >= MAX_PLAYERS) return;

  PlayerState &dest = players[p.slot];

  if (!dest.occupied || dest.deviceId != p.senderDeviceId) {
    // Host can repair missing roster information from state packets.
    dest.occupied = true;
    dest.deviceId = p.senderDeviceId;
    strncpy(dest.name, p.name, NAME_LEN-1);
    dest.colorIndex = p.colorIndex;
    rosterChanged = true;
  }

  bool changed =
    dest.life != p.life ||
    dest.poison != p.poison ||
    dest.tax != p.tax;

  if (!changed) {
    for (int i = 0; i < MAX_PLAYERS; i++) {
      if (dest.commanderReceived[i] != p.commanderReceived[i]) {
        changed = true;
        break;
      }
    }
  }

  dest.connected = true;
  dest.lastSeen = millis();
  dest.life = p.life;
  dest.poison = p.poison;
  dest.tax = p.tax;

  for (int i = 0; i < MAX_PLAYERS; i++) {
    dest.commanderReceived[i] = p.commanderReceived[i];
  }

  if (changed) remoteStateChanged = true;
}

void processNetworkPacket(const NetPacket &p) {
  if (p.magic != NET_MAGIC || p.protocol != NET_PROTOCOL) return;
  if (p.senderDeviceId == myDeviceId) return;

  if (p.type == MSG_HOST_BEACON) {
    rememberHost(p);
    return;
  }

  if (!gameActive && p.type != MSG_JOIN_REQUEST) return;

  if (p.type == MSG_JOIN_REQUEST) {
    processHostJoinRequest(p);
    return;
  }

  if (p.sessionId != sessionId) return;

  if (p.type == MSG_ROSTER) {
    applyRosterPacket(p);

    if (!isHost && mySlot >= 0) {
      saveAll();
    }

    return;
  }

  if (p.type == MSG_STATE) {
    applyStatePacket(p);
    return;
  }

  if (p.type == MSG_START) {
    gameStarted = true;
    gameActive = true;
    saveAll();

    if (myPlayerEliminated()) page = PAGE_ELIMINATED;
    else page = PAGE_GAME;

    redraw();
    return;
  }

  if (p.type == MSG_RESET) {
    resetGameTotals();
    gameStarted = true;
    gameActive = true;
    saveAll();

    if (myPlayerEliminated()) page = PAGE_ELIMINATED;
    else page = PAGE_GAME;

    redraw();
    return;
  }

  if (p.type == MSG_LEAVE) {
    int slot = slotForDevice(p.senderDeviceId);

    if (slot >= 0) {
      players[slot].connected = false;
      players[slot].lastSeen = 0;
      rosterChanged = true;
    }

    return;
  }
}

int findPodSlotById(uint32_t podId) {
  for (int i = 0; i < MAX_PODS; i++) {
    if (pods[i].valid && pods[i].podId == podId) return i;
  }
  return -1;
}

int firstEmptyPodSlot() {
  for (int i = 0; i < MAX_PODS; i++) {
    if (!pods[i].valid) return i;
  }
  return -1;
}

void processPodPacket(const PodPacket &p) {
  if (p.magic != NET_MAGIC || p.protocol != NET_PROTOCOL) return;
  if (p.type != MSG_POD_SAVE) return;
  if (p.senderDeviceId == myDeviceId) return;

  bool member = false;

  for (int i = 0; i < p.pod.memberCount && i < MAX_PLAYERS; i++) {
    if (p.pod.memberDeviceId[i] == myDeviceId) {
      member = true;
      break;
    }
  }

  if (!member) return;

  int slot = findPodSlotById(p.pod.podId);
  if (slot < 0) slot = firstEmptyPodSlot();

  // All three saved-pod slots are already occupied.
  // Do not overwrite an existing pod automatically.
  if (slot < 0 || slot >= MAX_PODS) return;

  pods[slot] = p.pod;
  saveAll();
}

void processRxQueues() {
  if (rxQueue != nullptr) {
    NetPacket p;

    while (xQueueReceive(rxQueue, &p, 0) == pdTRUE) {
      processNetworkPacket(p);
    }
  }

  if (podRxQueue != nullptr) {
    PodPacket p;

    while (xQueueReceive(podRxQueue, &p, 0) == pdTRUE) {
      processPodPacket(p);
    }
  }
}

// ============================================================
// HEARTBEAT / TIMEOUTS
// ============================================================

void updateNetworkTimers() {
  unsigned long now = millis();

  pruneDiscovery();

  if (isHost && gameActive && !soloMode &&
      now - lastHostBeaconAt >= HOST_BEACON_MS) {
    lastHostBeaconAt = now;
    sendHostBeacon();

    if (!gameStarted) sendFullRoster();
  }

  if (gameActive && !soloMode && mySlot >= 0 &&
      now - lastHeartbeatAt >= HEARTBEAT_MS) {
    lastHeartbeatAt = now;
    sendMyState();
  }

  // If this is a saved pod, keep re-advertising the pod record slowly.
  // Players do not each have to press SAVE.
  if (isHost && gameActive && !soloMode && activePodId != 0 &&
      now - lastPodSyncAt >= 5000) {
    lastPodSyncAt = now;

    int podSlot = findPodSlotById(activePodId);
    if (podSlot >= 0) sendPodToGroup(pods[podSlot]);
  }

  if (gameActive && !soloMode) {
    for (int i = 0; i < targetPlayerCount; i++) {
      if (!players[i].occupied) continue;
      if (players[i].deviceId == myDeviceId) continue;

      bool wasConnected = players[i].connected;

      if (players[i].lastSeen != 0 &&
          now - players[i].lastSeen >= PEER_TIMEOUT_MS) {
        players[i].connected = false;
      }

      if (wasConnected != players[i].connected) {
        rosterChanged = true;
      }
    }
  }
}

// ============================================================
// GAME CREATION / LEAVE
// ============================================================

void startSoloGame() {
  clearRoster();

  soloMode = true;
  gameActive = true;
  gameStarted = true;
  isHost = true;
  sessionId = makeSessionId();
  activePodId = 0;
  targetPlayerCount = 1;

  fillLocalPlayer(0);

  saveAll();
  page = PAGE_GAME;
  redraw();
}

void beginHostGame(uint8_t count, uint32_t podId) {
  clearRoster();

  soloMode = false;
  gameActive = true;
  gameStarted = false;
  isHost = true;

  sessionId = makeSessionId();
  activePodId = podId;
  targetPlayerCount = constrain(count, 2, 6);

  fillLocalPlayer(0);

  saveAll();
  lastHostBeaconAt = 0;

  page = PAGE_CREATE_LOBBY;
  redraw();
}

void joinDiscoveredGame(int idx) {
  if (idx < 0 || idx >= MAX_DISCOVERED_GAMES) return;
  if (!discovered[idx].valid) return;

  clearRoster();

  soloMode = false;
  gameActive = true;
  gameStarted = false;
  isHost = false;

  sessionId = discovered[idx].sessionId;
  activePodId = discovered[idx].podId;
  targetPlayerCount = discovered[idx].targetCount;

  mySlot = -1;

  saveAll();
  sendJoinRequest(sessionId);

  page = PAGE_CREATE_LOBBY;
  redraw();
}

bool canRejoinLastGame() {
  return
    !gameActive &&
    gameStarted &&
    !soloMode &&
    sessionId != 0 &&
    mySlot >= 0 &&
    mySlot < MAX_PLAYERS;
}

void rejoinLastGame() {
  if (!canRejoinLastGame()) return;

  gameActive = true;

  if (mySlot >= 0 && mySlot < MAX_PLAYERS) {
    players[mySlot].connected = true;
    players[mySlot].lastSeen = millis();
  }

  saveAll();

  if (isHost) {
    // If the host was the one who accidentally left, resume hosting.
    sendHostBeacon();
    sendFullRoster();

    NetPacket startPacket;
    fillPacketBase(startPacket, MSG_START);
    sendRaw(&startPacket, sizeof(startPacket));
  } else {
    // The original host recognizes our unique device ID and restores
    // the same player slot even though the game has already started.
    sendJoinRequest(sessionId);
  }

  sendMyState();
  page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
  redraw();
}

void leaveCurrentGame() {
  sendLeave();

  // Preserve a started multiplayer game's session/roster so an accidental
  // leave can be recovered from Home with REJOIN GAME.
  if (gameStarted && !soloMode && sessionId != 0 && mySlot >= 0) {
    gameActive = false;

    if (mySlot < MAX_PLAYERS) {
      players[mySlot].connected = false;
    }

    saveAll();
    goHome();
    return;
  }

  // A lobby that never started (or solo session) is discarded normally.
  gameActive = false;
  gameStarted = false;
  soloMode = false;
  isHost = false;
  sessionId = 0;
  activePodId = 0;
  targetPlayerCount = 0;
  mySlot = -1;

  clearRoster();
  saveAll();

  goHome();
}

void goHome() {
  page = PAGE_HOME;
  selectedPlayer = -1;
  selectedPod = -1;
  lifePopupActive = false;
  redraw();
}

// ============================================================
// SAVED PODS
// ============================================================

void buildPodFromCurrentGame(SavedPod &pod, const char* podName) {
  memset(&pod, 0, sizeof(pod));

  pod.valid = true;
  pod.podId = activePodId != 0 ? activePodId : makePodId();

  strncpy(pod.name, podName, POD_NAME_LEN-1);

  pod.memberCount = min((int)targetPlayerCount, MAX_PLAYERS);

  for (int i = 0; i < pod.memberCount; i++) {
    if (!players[i].occupied) continue;

    pod.memberDeviceId[i] = players[i].deviceId;
    strncpy(pod.memberName[i], players[i].name, NAME_LEN-1);
    pod.memberColor[i] = players[i].colorIndex;
  }
}

void saveCurrentGameAsPod(int slot, const char* podName) {
  if (slot < 0 || slot >= MAX_PODS) return;
  if (!gameActive || soloMode || targetPlayerCount < 2) return;

  SavedPod newPod;
  buildPodFromCurrentGame(newPod, podName);

  pods[slot] = newPod;
  activePodId = newPod.podId;

  saveAll();

  sendPodToGroup(newPod);
}

void launchSavedPod(int slot) {
  if (slot < 0 || slot >= MAX_PODS) return;
  if (!pods[slot].valid) return;

  selectedPod = slot;

  // The device that taps PLAY becomes the host.
  // Any powered-on members sitting at HOME with this same pod saved
  // will auto-join when they hear its beacon.
  beginHostGame(pods[slot].memberCount, pods[slot].podId);
}

// ============================================================
// LIFE POPUP
// ============================================================

void showLifePopup(int delta) {
  if (delta == 0) return;

  bool sameDirection =
    lifePopupActive &&
    (
      (lifePopupDelta > 0 && delta > 0) ||
      (lifePopupDelta < 0 && delta < 0)
    );

  if (sameDirection) lifePopupDelta += delta;
  else lifePopupDelta = delta;

  lifePopupActive = true;
  lifePopupUntil = millis() + LIFE_POPUP_MS;
}

void updateLifePopupTimer() {
  if (!lifePopupActive) return;

  if ((long)(millis() - lifePopupUntil) >= 0) {
    lifePopupActive = false;
    lifePopupDelta = 0;

    if (page == PAGE_GAME) {
      display.fillRect(0, 128, 320, 20, TFT_BLACK);
      centeredText("TAP PLAYER FOR COMMANDER DAMAGE", 160, 138, TFT_LIGHTGREY, 1);
    }
  }
}

// ============================================================
// HOME
// ============================================================

void drawHomeScreen() {
  display.fillScreen(TFT_BLACK);

  centeredText("COMMANDER COUNTER", 160, 17, colorForIndex(profile.colorIndex), 2);
  centeredText(profile.name, 160, 39, TFT_WHITE, 1);

  int y = 55;

  if (gameActive) {
    drawButton(40, y, 240, 31, "RESUME GAME", TFT_GREEN, 1);
    y += 37;
  }
  else if (canRejoinLastGame()) {
    drawButton(40, y, 240, 31, "REJOIN GAME", TFT_GREEN, 1);
    y += 37;
  }

  drawButton(40, y, 240, 31, "NEW GAME", TFT_CYAN, 1);
  y += 37;

  drawButton(40, y, 240, 31, "SAVED PODS", TFT_MAGENTA, 1);
  y += 37;

  drawButton(40, y, 240, 31, "SOLO MODE", TFT_YELLOW, 1);
  y += 37;

  drawButton(40, y, 240, 31, "SETTINGS", TFT_WHITE, 1);

  leftText("v9.5 beta", 8, 231, TFT_DARKGREY, 1);
  centeredText("BRI " + String(profile.brightness) + "%", 278, 231, TFT_LIGHTGREY, 1);
}

// ============================================================
// PLAYER COUNT
// ============================================================

void drawPlayerCountScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("HOW MANY PLAYERS?", 185, 20, TFT_WHITE, 2);

  int xs[3] = {25, 120, 215};
  int ys[2] = {65, 145};

  int n = 1;

  for (int row = 0; row < 2; row++) {
    for (int col = 0; col < 3; col++) {
      drawButton(xs[col], ys[row], 80, 60, String(n), colorForIndex((n-1) % COLOR_COUNT), 4);
      n++;
    }
  }
}

// ============================================================
// MULTIPLAYER CHOICE
// ============================================================

void drawMultiplayerChoiceScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText(String(targetPlayerCount) + " PLAYER GAME", 185, 20, TFT_WHITE, 2);

  drawButton(35, 72, 250, 58, "CREATE GAME", TFT_GREEN, 2);
  drawButton(35, 150, 250, 58, "JOIN GAME", TFT_CYAN, 2);
}

// ============================================================
// LOBBY
// ============================================================

void drawLobbyPlayerRow(int slot, int y) {
  bool occupied = players[slot].occupied;

  if (!occupied) {
    display.drawRoundRect(20, y, 280, 27, 5, TFT_DARKGREY);
    leftText(String(slot + 1) + ". WAITING...", 30, y + 14, TFT_DARKGREY, 1);
    return;
  }

  uint16_t c = colorForIndex(players[slot].colorIndex);

  display.drawRoundRect(20, y, 280, 27, 5, c);

  String status = players[slot].connected ? "READY" : "OFFLINE";

  leftText(
    String(slot + 1) + ". " + shortName(players[slot].name, 12),
    30, y + 14, c, 1
  );

  centeredText(
    status,
    262, y + 14,
    players[slot].connected ? TFT_GREEN : TFT_RED,
    1
  );
}

void drawCreateLobbyScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "LEAVE", TFT_RED, 1);

  if (isHost) {
    centeredText("GAME LOBBY - HOST", 190, 17, TFT_WHITE, 2);
  } else {
    centeredText("GAME LOBBY", 190, 17, TFT_WHITE, 2);
  }

  centeredText(
    String(occupiedCount()) + " / " + String(targetPlayerCount),
    160, 42, TFT_LIGHTGREY, 1
  );

  int startY = 58;
  int rowH = 29;

  for (int i = 0; i < targetPlayerCount; i++) {
    drawLobbyPlayerRow(i, startY + i * rowH);
  }

  if (isHost && occupiedCount() == targetPlayerCount) {
    drawButton(95, 210, 130, 25, "START GAME", TFT_GREEN, 1);
  } else if (!isHost && mySlot < 0) {
    centeredText("CONNECTING...", 160, 225, TFT_YELLOW, 1);
  }
}

// ============================================================
// JOIN BROWSER
// ============================================================

void drawJoinBrowserScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("NEARBY GAMES", 185, 20, TFT_WHITE, 2);

  pruneDiscovery();

  int shown = 0;

  for (int i = 0; i < MAX_DISCOVERED_GAMES; i++) {
    if (!discovered[i].valid) continue;

    int y = 58 + shown * 54;

    display.drawRoundRect(15, y, 290, 46, 6, TFT_CYAN);

    leftText(
      shortName(discovered[i].hostName, 12) + "'S GAME",
      25, y + 14, TFT_CYAN, 1
    );

    leftText(
      String(discovered[i].joinedCount) + "/" +
      String(discovered[i].targetCount) + " PLAYERS",
      25, y + 32, TFT_WHITE, 1
    );

    centeredText("JOIN", 270, y + 24, TFT_GREEN, 1);

    shown++;
  }

  if (shown == 0) {
    centeredText("SEARCHING...", 160, 110, TFT_YELLOW, 2);
    centeredText("Have another counter CREATE GAME", 160, 145, TFT_LIGHTGREY, 1);
  }
}

// ============================================================
// MAIN GAME
// ============================================================

void drawMainHeader() {
  if (mySlot < 0) return;

  PlayerState &me = players[mySlot];

  display.fillRect(0, 0, 320, 45, TFT_BLACK);

  centeredText(
    shortName(me.name, 12),
    160, 15,
    colorForIndex(me.colorIndex),
    2
  );

  centeredText(
    "P:" + String(me.poison),
    33, 16,
    me.poison >= 10 ? TFT_RED : TFT_GREEN,
    1
  );

  centeredText(
    "T:" + String(me.tax),
    287, 16,
    TFT_YELLOW,
    1
  );

  if (!soloMode) {
    int connected = connectedCount();
    centeredText(
      "SYNC " + String(connected) + "/" + String(targetPlayerCount),
      270, 37,
      connected >= targetPlayerCount ? TFT_GREEN : TFT_LIGHTGREY,
      1
    );
  }
}

void drawMyLifeArea() {
  if (mySlot < 0) return;

  PlayerState &me = players[mySlot];

  display.fillRect(0, 45, 320, 82, TFT_BLACK);

  drawButton(8, 54, 68, 64, "-1", TFT_RED, 4);
  drawButton(244, 54, 68, 64, "+1", TFT_GREEN, 4);

  centeredText(String(me.life), 160, 82, TFT_WHITE, 6);

  if (lifePopupActive) {
    String msg = "LIFE ";
    if (lifePopupDelta > 0) msg += "+";
    msg += String(lifePopupDelta);

    centeredText(
      msg,
      160, 116,
      lifePopupDelta > 0 ? TFT_GREEN : TFT_RED,
      1
    );
  }
}

void drawOpponentCard(
  int slot,
  int x,
  int y,
  int w,
  int h,
  bool compact
) {
  if (slot < 0 || slot >= MAX_PLAYERS) return;
  if (!players[slot].occupied) return;

  PlayerState &p = players[slot];
  uint16_t c = colorForIndex(p.colorIndex);

  int receivedCommander = 0;
  if (mySlot >= 0 && mySlot < MAX_PLAYERS) {
    receivedCommander = players[mySlot].commanderReceived[slot];
  }

  display.drawRoundRect(x, y, w, h, 5, c);
  display.drawRoundRect(x+1, y+1, w-2, h-2, 4, c);

  if (!p.connected && !soloMode) {
    centeredText("OFFLINE", x + w/2, y + h/2, TFT_RED, 1);
    return;
  }

  if (compact) {
    centeredText(shortName(p.name, 7), x + w/2, y + 9, c, 1);
    centeredText(String(p.life), x + w/2, y + 25, TFT_WHITE, 2);

    // P = poison on that opponent.
    // CD = commander damage I have received from that opponent.
    centeredText(
      "P:" + String(p.poison) + " CD:" + String(receivedCommander),
      x + w/2, y + h - 8,
      receivedCommander >= 21 ? TFT_RED : TFT_GREEN,
      1
    );
  } else {
    centeredText(shortName(p.name, 10), x + w/2, y + 13, c, 1);
    centeredText(String(p.life), x + w/2, y + 38, TFT_WHITE, 3);
    centeredText(
      "P:" + String(p.poison) + "   CD:" + String(receivedCommander),
      x + w/2, y + h - 12,
      receivedCommander >= 21 ? TFT_RED : TFT_GREEN,
      1
    );
  }
}

void getOtherSlots(int out[MAX_PLAYERS-1], int &count) {
  count = 0;

  for (int i = 0; i < targetPlayerCount; i++) {
    if (!players[i].occupied) continue;
    if (i == mySlot) continue;

    out[count++] = i;
  }
}

void drawOpponentArea() {
  display.fillRect(0, 148, 320, 92, TFT_BLACK);

  if (soloMode || targetPlayerCount <= 1) {
    centeredText("SOLO MODE", 160, 168, TFT_YELLOW, 2);
    centeredText("Life • Poison • Tax", 160, 195, TFT_LIGHTGREY, 1);
    centeredText("Tap P or T at the top to adjust", 160, 218, TFT_LIGHTGREY, 1);
    return;
  }

  int others[MAX_PLAYERS-1];
  int count = 0;
  getOtherSlots(others, count);

  if (count == 1) {
    drawOpponentCard(others[0], 55, 155, 210, 78, false);
  }
  else if (count == 2) {
    drawOpponentCard(others[0], 5, 155, 152, 78, false);
    drawOpponentCard(others[1], 163, 155, 152, 78, false);
  }
  else if (count == 3) {
    drawOpponentCard(others[0], 5, 155, 100, 78, false);
    drawOpponentCard(others[1], 110, 155, 100, 78, false);
    drawOpponentCard(others[2], 215, 155, 100, 78, false);
  }
  else if (count == 4) {
    int xs[4] = {2, 81, 160, 239};

    for (int i = 0; i < 4; i++) {
      drawOpponentCard(others[i], xs[i], 155, 77, 78, true);
    }
  }
  else if (count == 5) {
    // Six-player layout: 3 cards on first row, 2 on second.
    drawOpponentCard(others[0], 2,   151, 104, 42, true);
    drawOpponentCard(others[1], 108, 151, 104, 42, true);
    drawOpponentCard(others[2], 214, 151, 104, 42, true);

    drawOpponentCard(others[3], 2,   196, 157, 42, true);
    drawOpponentCard(others[4], 161, 196, 157, 42, true);
  }
}

void drawGameScreen() {
  display.fillScreen(TFT_BLACK);

  if (mySlot < 0 || mySlot >= MAX_PLAYERS) {
    centeredText("WAITING FOR PLAYER SLOT", 160, 120, TFT_YELLOW, 1);
    return;
  }

  drawMainHeader();
  drawMyLifeArea();

  display.fillRect(0, 127, 320, 21, TFT_BLACK);

  if (!soloMode) {
    centeredText("TAP PLAYER FOR COMMANDER DAMAGE", 160, 138, TFT_LIGHTGREY, 1);
  } else {
    centeredText("TAP NAME FOR MENU", 160, 138, TFT_LIGHTGREY, 1);
  }

  drawOpponentArea();
}

// ============================================================
// COMMANDER DAMAGE
// ============================================================

void drawCommanderScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);

  if (selectedPlayer < 0 || selectedPlayer >= MAX_PLAYERS ||
      !players[selectedPlayer].occupied ||
      mySlot < 0) {
    centeredText("PLAYER UNAVAILABLE", 160, 120, TFT_RED, 2);
    return;
  }

  PlayerState &other = players[selectedPlayer];
  PlayerState &me = players[mySlot];

  int received = me.commanderReceived[selectedPlayer];
  int dealt = other.commanderReceived[mySlot];

  centeredText("DAMAGE FROM", 190, 16, TFT_WHITE, 1);
  centeredText(shortName(other.name, 12), 190, 39, colorForIndex(other.colorIndex), 2);

  centeredText(String(received) + " / 21", 160, 73, colorForIndex(other.colorIndex), 3);

  if (!myPlayerEliminated()) {
    drawButton(5,   100, 72, 47, "-5", TFT_RED, 2);
    drawButton(83,  100, 72, 47, "-1", TFT_RED, 2);
    drawButton(161, 100, 72, 47, "+1", TFT_GREEN, 2);
    drawButton(239, 100, 72, 47, "+5", TFT_GREEN, 2);
  } else {
    centeredText("SPECTATOR - VIEW ONLY", 160, 124, TFT_RED, 1);
  }

  centeredText(
    "YOUR COMMANDER TO " + shortName(other.name, 10),
    160, 169, TFT_LIGHTGREY, 1
  );

  centeredText(String(dealt) + " / 21", 160, 194, colorForIndex(me.colorIndex), 3);

  centeredText(
    "LIFE " + String(other.life) + "   P:" + String(other.poison),
    160, 224, TFT_WHITE, 1
  );
}

// ============================================================
// POISON / TAX
// ============================================================

void drawPoisonScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("POISON", 160, 40, TFT_GREEN, 3);

  if (mySlot >= 0) {
    centeredText(String(players[mySlot].poison), 160, 105, TFT_WHITE, 6);
  }

  drawButton(40, 160, 100, 60, "-1", TFT_RED, 3);
  drawButton(180, 160, 100, 60, "+1", TFT_GREEN, 3);
}

void drawTaxScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("COMMANDER TAX", 160, 40, TFT_YELLOW, 2);

  if (mySlot >= 0) {
    centeredText("+" + String(players[mySlot].tax), 160, 105, TFT_WHITE, 6);
  }

  drawButton(40, 160, 100, 60, "-2", TFT_RED, 3);
  drawButton(180, 160, 100, 60, "+2", TFT_GREEN, 3);
}


void redrawPoisonValueOnly() {
  // Clear only the numeric readout area. Do NOT repaint the whole page.
  display.fillRect(90, 70, 140, 75, TFT_BLACK);

  if (mySlot >= 0) {
    centeredText(String(players[mySlot].poison), 160, 105, TFT_WHITE, 6);
  }
}

void redrawTaxValueOnly() {
  // Clear only the numeric readout area. Do NOT repaint the whole page.
  display.fillRect(85, 70, 150, 75, TFT_BLACK);

  if (mySlot >= 0) {
    centeredText("+" + String(players[mySlot].tax), 160, 105, TFT_WHITE, 6);
  }
}

// ============================================================
// ELIMINATED / SPECTATOR
// ============================================================

void drawEliminatedScreen() {
  display.fillScreen(TFT_BLACK);

  if (mySlot < 0) return;

  PlayerState &me = players[mySlot];

  centeredText(shortName(me.name, 10) + " - OUT", 115, 17, TFT_RED, 2);
  drawButton(250, 4, 65, 28, "MENU", TFT_WHITE, 1);

  centeredText(eliminationReason(), 160, 40, TFT_LIGHTGREY, 1);
  drawButton(90, 52, 140, 48, "REVIVE", TFT_GREEN, 2);

  int others[MAX_PLAYERS-1];
  int count = 0;
  getOtherSlots(others, count);

  if (count <= 3) {
    int w = count == 1 ? 210 : (count == 2 ? 152 : 100);
    int xs3[3] = {5, 110, 215};

    if (count == 1) {
      drawOpponentCard(others[0], 55, 115, 210, 118, false);
    }
    else if (count == 2) {
      drawOpponentCard(others[0], 5, 115, 152, 118, false);
      drawOpponentCard(others[1], 163, 115, 152, 118, false);
    }
    else if (count == 3) {
      for (int i = 0; i < 3; i++) {
        drawOpponentCard(others[i], xs3[i], 115, 100, 118, false);
      }
    }
  }
  else {
    // 4 or 5 opponents: compact two-row spectator grid.
    int positions[5][4] = {
      {5, 112, 100, 57},
      {110, 112, 100, 57},
      {215, 112, 100, 57},
      {5, 174, 152, 61},
      {163, 174, 152, 61}
    };

    for (int i = 0; i < count && i < 5; i++) {
      drawOpponentCard(
        others[i],
        positions[i][0],
        positions[i][1],
        positions[i][2],
        positions[i][3],
        true
      );
    }
  }
}

// ============================================================
// MENU
// ============================================================

void drawMenuScreen() {
  display.fillScreen(TFT_BLACK);

  centeredText("MENU", 160, 17, TFT_WHITE, 2);

  drawButton(45, 42, 230, 34, "RETURN TO GAME", TFT_GREEN, 1);
  drawButton(45, 82, 230, 34, "SAVE CURRENT POD", TFT_MAGENTA, 1);
  drawButton(45, 122, 230, 34, "SETTINGS", TFT_CYAN, 1);
  drawButton(45, 162, 230, 34, "NEW GAME", TFT_RED, 1);
  drawButton(45, 202, 230, 34, "LEAVE TO HOME", TFT_YELLOW, 1);
}

// ============================================================
// NEW GAME CONFIRM
// ============================================================

void drawNewGameConfirmScreen() {
  display.fillScreen(TFT_BLACK);

  centeredText("RESET CURRENT GAME?", 160, 42, TFT_RED, 2);
  centeredText("This resets all current totals.", 160, 78, TFT_WHITE, 1);
  centeredText("40 life / 0 poison / 0 tax", 160, 99, TFT_LIGHTGREY, 1);
  centeredText("0 commander damage", 160, 118, TFT_LIGHTGREY, 1);

  drawButton(35, 170, 110, 55, "CANCEL", TFT_GREEN, 1);
  drawButton(175, 170, 110, 55, "RESET", TFT_RED, 2);
}

// ============================================================
// SETTINGS
// ============================================================

void drawSettingsScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("SETTINGS", 185, 20, TFT_WHITE, 2);

  drawButton(35, 55, 250, 34, "NAME: " + String(profile.name), colorForIndex(profile.colorIndex), 1);
  drawButton(35, 96, 250, 34, "PLAYER COLOR", colorForIndex(profile.colorIndex), 1);
  drawButton(35, 137, 250, 34, "BRIGHTNESS " + String(profile.brightness) + "%", TFT_YELLOW, 1);
  drawButton(35, 178, 120, 34, "ABOUT", TFT_CYAN, 1);
  drawButton(165, 178, 120, 34, "FACTORY RESET", TFT_RED, 1);
}

void drawNameEditorScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);

  centeredText(editingPodName ? "POD NAME" : "PLAYER NAME", 190, 18, TFT_WHITE, 2);

  display.drawRoundRect(50, 38, 220, 30, 5, TFT_CYAN);
  centeredText(String(editBuffer), 160, 53, TFT_WHITE, 2);

  const char* rows[] = {
    "ABCDEFG",
    "HIJKLMN",
    "OPQRSTU",
    "VWXYZ<-"
  };

  int y0 = 78;

  for (int row = 0; row < 4; row++) {
    int len = strlen(rows[row]);

    for (int col = 0; col < len; col++) {
      int x = 9 + col * 44;
      int y = y0 + row * 36;

      String label = String(rows[row][col]);

      if (row == 3 && col == 5) label = "<";

      drawButton(x, y, 38, 30, label, TFT_LIGHTGREY, 1);
    }
  }

  drawButton(80, 220, 160, 18, "DONE", TFT_GREEN, 1);
}


void redrawNameBufferOnly() {
  // Only update the text-entry box while typing/backspacing.
  // This prevents the keyboard/buttons from flashing on every key press.
  display.fillRect(52, 40, 216, 26, TFT_BLACK);
  centeredText(String(editBuffer), 160, 53, TFT_WHITE, 2);
}

void drawColorSettingsScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("PLAYER COLOR", 190, 20, TFT_WHITE, 2);

  for (int i = 0; i < COLOR_COUNT; i++) {
    int col = i % 2;
    int row = i / 2;

    int x = col == 0 ? 20 : 165;
    int y = 48 + row * 37;

    bool selected = profile.colorIndex == i;

    drawButton(
      x, y, 135, 30,
      paletteNames[i],
      palette[i],
      1,
      selected
    );
  }
}

void drawBrightnessScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("BRIGHTNESS", 190, 20, TFT_WHITE, 2);

  centeredText(String(profile.brightness) + "%", 160, 90, TFT_WHITE, 5);

  drawButton(35, 145, 100, 55, "-10", TFT_RED, 2);
  drawButton(185, 145, 100, 55, "+10", TFT_GREEN, 2);

  centeredText("Preview updates immediately", 160, 220, TFT_LIGHTGREY, 1);
}

// ============================================================
// SAVED PODS
// ============================================================

void drawPodsScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("SAVED PODS", 185, 20, TFT_WHITE, 2);

  for (int i = 0; i < MAX_PODS; i++) {
    int y = 54 + i * 58;

    if (!pods[i].valid) {
      display.drawRoundRect(15, y, 290, 48, 6, TFT_DARKGREY);
      leftText(String(i+1) + ". EMPTY", 25, y + 24, TFT_DARKGREY, 1);
      continue;
    }

    display.drawRoundRect(15, y, 290, 48, 6, TFT_MAGENTA);

    leftText(
      String(i+1) + ". " + shortName(pods[i].name, 12),
      25, y + 14, TFT_MAGENTA, 1
    );

    leftText(
      String(pods[i].memberCount) + " MEMBERS",
      25, y + 34, TFT_WHITE, 1
    );

    drawButton(205, y + 7, 50, 34, "PLAY", TFT_GREEN, 1);
    drawButton(260, y + 7, 40, 34, "DEL", TFT_RED, 1);
  }
}

void drawPodDeleteConfirmScreen() {
  display.fillScreen(TFT_BLACK);

  centeredText("DELETE POD?", 160, 45, TFT_RED, 2);

  if (selectedPod >= 0 && selectedPod < MAX_PODS && pods[selectedPod].valid) {
    centeredText(pods[selectedPod].name, 160, 80, TFT_WHITE, 2);
  }

  centeredText("This does not reset the device.", 160, 115, TFT_LIGHTGREY, 1);

  drawButton(35, 170, 110, 55, "CANCEL", TFT_GREEN, 1);
  drawButton(175, 170, 110, 55, "DELETE", TFT_RED, 2);
}

// ============================================================
// ABOUT / FACTORY RESET
// ============================================================

void drawAboutScreen() {
  display.fillScreen(TFT_BLACK);

  drawButton(5, 5, 55, 28, "BACK", TFT_WHITE, 1);
  centeredText("ABOUT", 185, 20, TFT_WHITE, 2);

  centeredText("Commander Counter", 160, 65, colorForIndex(profile.colorIndex), 2);
  centeredText("Firmware v9.5 beta", 160, 92, TFT_LIGHTGREY, 1);

  char idText[20];
  sprintf(idText, "ID %08lX", (unsigned long)myDeviceId);

  centeredText(idText, 160, 120, TFT_WHITE, 1);
  centeredText("ESP-NOW channel 1", 160, 145, TFT_LIGHTGREY, 1);
  centeredText("1-6 player support", 160, 170, TFT_LIGHTGREY, 1);
}

void drawFactoryResetConfirmScreen() {
  display.fillScreen(TFT_BLACK);

  centeredText("FACTORY RESET?", 160, 45, TFT_RED, 2);
  centeredText("Deletes profile, pods, and game.", 160, 85, TFT_WHITE, 1);
  centeredText("This cannot be undone.", 160, 110, TFT_YELLOW, 1);

  drawButton(35, 170, 110, 55, "CANCEL", TFT_GREEN, 1);
  drawButton(175, 170, 110, 55, "RESET", TFT_RED, 2);
}

// ============================================================
// REDRAW
// ============================================================

void redraw() {
  switch (page) {
    case PAGE_HOME: drawHomeScreen(); break;
    case PAGE_PLAYER_COUNT: drawPlayerCountScreen(); break;
    case PAGE_MULTIPLAYER_CHOICE: drawMultiplayerChoiceScreen(); break;
    case PAGE_CREATE_LOBBY: drawCreateLobbyScreen(); break;
    case PAGE_JOIN_BROWSER: drawJoinBrowserScreen(); break;
    case PAGE_GAME: drawGameScreen(); break;
    case PAGE_COMMANDER: drawCommanderScreen(); break;
    case PAGE_POISON: drawPoisonScreen(); break;
    case PAGE_TAX: drawTaxScreen(); break;
    case PAGE_MENU: drawMenuScreen(); break;
    case PAGE_NEW_GAME_CONFIRM: drawNewGameConfirmScreen(); break;
    case PAGE_SETTINGS: drawSettingsScreen(); break;
    case PAGE_SETTINGS_NAME: drawNameEditorScreen(); break;
    case PAGE_SETTINGS_COLOR: drawColorSettingsScreen(); break;
    case PAGE_SETTINGS_BRIGHTNESS: drawBrightnessScreen(); break;
    case PAGE_PODS: drawPodsScreen(); break;
    case PAGE_POD_DELETE_CONFIRM: drawPodDeleteConfirmScreen(); break;
    case PAGE_ABOUT: drawAboutScreen(); break;
    case PAGE_FACTORY_RESET_CONFIRM: drawFactoryResetConfirmScreen(); break;
    case PAGE_ELIMINATED: drawEliminatedScreen(); break;
  }
}

// ============================================================
// GAME ACTIONS
// ============================================================

void applyMyStateChange() {
  if (mySlot < 0 || mySlot >= MAX_PLAYERS) return;

  players[mySlot].connected = true;
  players[mySlot].lastSeen = millis();

  saveAll();

  if (!soloMode) sendMyState();
}

void changeMyLife(int delta) {
  if (mySlot < 0) return;
  if (myPlayerEliminated()) return;

  players[mySlot].life += delta;
  changedDuringPress = true;

  showLifePopup(delta);
  applyMyStateChange();

  if (myPlayerEliminated()) {
    holdAction = HOLD_NONE;
    page = PAGE_ELIMINATED;
    redraw();
    return;
  }

  // Partial redraw: keeps the game screen from flickering.
  drawMyLifeArea();
}

void adjustPoison(int delta) {
  if (mySlot < 0) return;
  if (myPlayerEliminated()) return;

  int newValue = (int)players[mySlot].poison + delta;
  players[mySlot].poison = constrain(newValue, 0, 255);

  applyMyStateChange();

  if (myPlayerEliminated()) {
    page = PAGE_ELIMINATED;
    redraw();
    return;
  }

  redrawPoisonValueOnly();
}

void adjustTax(int delta) {
  if (mySlot < 0) return;
  if (myPlayerEliminated()) return;

  int newValue = (int)players[mySlot].tax + delta;
  players[mySlot].tax = constrain(newValue, 0, 255);

  applyMyStateChange();
  redrawTaxValueOnly();
}

void adjustCommanderDamage(int delta) {
  if (mySlot < 0 || selectedPlayer < 0) return;
  if (myPlayerEliminated()) return;

  PlayerState &me = players[mySlot];

  int oldValue = me.commanderReceived[selectedPlayer];
  int newValue = constrain(oldValue + delta, 0, 255);

  int actualDelta = newValue - oldValue;
  if (actualDelta == 0) return;

  me.commanderReceived[selectedPlayer] = newValue;

  // Commander damage also changes life.
  me.life -= actualDelta;

  showLifePopup(-actualDelta);
  applyMyStateChange();

  if (myPlayerEliminated()) {
    page = PAGE_ELIMINATED;
    redraw();
    return;
  }

  drawCommanderScreen();
}

void resetCurrentGame() {
  resetGameTotals();
  saveAll();

  if (!soloMode) {
    if (isHost) sendReset();
    sendMyState();
  }

  page = PAGE_GAME;
  redraw();
}

// ============================================================
// CARD HIT TESTING
// ============================================================

int tappedOpponentCard(int x, int y, bool spectator) {
  int others[MAX_PLAYERS-1];
  int count = 0;
  getOtherSlots(others, count);

  if (!spectator) {
    if (count == 1) {
      if (inside(x, y, 55, 155, 210, 78)) return others[0];
    }
    else if (count == 2) {
      if (inside(x, y, 5, 155, 152, 78)) return others[0];
      if (inside(x, y, 163, 155, 152, 78)) return others[1];
    }
    else if (count == 3) {
      int xs[3] = {5, 110, 215};

      for (int i = 0; i < 3; i++) {
        if (inside(x, y, xs[i], 155, 100, 78)) return others[i];
      }
    }
    else if (count == 4) {
      int xs[4] = {2, 81, 160, 239};

      for (int i = 0; i < 4; i++) {
        if (inside(x, y, xs[i], 155, 77, 78)) return others[i];
      }
    }
    else if (count == 5) {
      int boxes[5][4] = {
        {2,151,104,42},
        {108,151,104,42},
        {214,151,104,42},
        {2,196,157,42},
        {161,196,157,42}
      };

      for (int i = 0; i < 5; i++) {
        if (inside(x, y, boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3])) {
          return others[i];
        }
      }
    }
  }
  else {
    if (count == 1) {
      if (inside(x, y, 55, 115, 210, 118)) return others[0];
    }
    else if (count == 2) {
      if (inside(x, y, 5, 115, 152, 118)) return others[0];
      if (inside(x, y, 163, 115, 152, 118)) return others[1];
    }
    else if (count == 3) {
      int xs[3] = {5, 110, 215};

      for (int i = 0; i < 3; i++) {
        if (inside(x, y, xs[i], 115, 100, 118)) return others[i];
      }
    }
    else {
      int boxes[5][4] = {
        {5,112,100,57},
        {110,112,100,57},
        {215,112,100,57},
        {5,174,152,61},
        {163,174,152,61}
      };

      for (int i = 0; i < count && i < 5; i++) {
        if (inside(x, y, boxes[i][0], boxes[i][1], boxes[i][2], boxes[i][3])) {
          return others[i];
        }
      }
    }
  }

  return -1;
}

// ============================================================
// NAME EDITOR
// ============================================================

void beginEditName(bool podNameMode) {
  memset(editBuffer, 0, sizeof(editBuffer));
  editingPodName = podNameMode;

  if (podNameMode) {
    strncpy(editBuffer, "POD", NAME_LEN-1);
  } else {
    strncpy(editBuffer, profile.name, NAME_LEN-1);
  }

  page = PAGE_SETTINGS_NAME;
  redraw();
}

void appendEditChar(char c) {
  int len = strlen(editBuffer);
  if (len >= NAME_LEN - 1) return;

  editBuffer[len] = c;
  editBuffer[len+1] = '\0';

  redrawNameBufferOnly();
}

void backspaceEdit() {
  int len = strlen(editBuffer);
  if (len <= 0) return;

  editBuffer[len-1] = '\0';
  redrawNameBufferOnly();
}

void finishNameEdit() {
  if (strlen(editBuffer) == 0) {
    strncpy(editBuffer, editingPodName ? "POD" : "PLAYER", NAME_LEN-1);
  }

  if (editingPodName) {
    int slot = selectedPod;

    if (slot < 0 || slot >= MAX_PODS) {
      slot = firstEmptyPodSlot();
    }

    saveCurrentGameAsPod(slot, editBuffer);
    page = PAGE_MENU;
    redraw();
  } else {
    strncpy(profile.name, editBuffer, NAME_LEN-1);
    profile.name[NAME_LEN-1] = '\0';

    if (mySlot >= 0 && mySlot < MAX_PLAYERS &&
        players[mySlot].deviceId == myDeviceId) {
      strncpy(players[mySlot].name, profile.name, NAME_LEN-1);
      if (!soloMode) sendMyState();
    }

    saveAll();
    page = PAGE_SETTINGS;
    redraw();
  }
}

// ============================================================
// TOUCH HANDLING
// ============================================================

void handleHomeTouch(int x, int y) {
  int y0 = 55;

  if (gameActive) {
    if (inside(x, y, 40, y0, 240, 31)) {
      if (gameStarted) {
        page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
      } else {
        page = PAGE_CREATE_LOBBY;
      }

      redraw();
      return;
    }

    y0 += 37;
  }
  else if (canRejoinLastGame()) {
    if (inside(x, y, 40, y0, 240, 31)) {
      rejoinLastGame();
      return;
    }

    y0 += 37;
  }

  if (inside(x, y, 40, y0, 240, 31)) {
    page = PAGE_PLAYER_COUNT;
    redraw();
    return;
  }

  y0 += 37;

  if (inside(x, y, 40, y0, 240, 31)) {
    page = PAGE_PODS;
    redraw();
    return;
  }

  y0 += 37;

  if (inside(x, y, 40, y0, 240, 31)) {
    startSoloGame();
    return;
  }

  y0 += 37;

  if (inside(x, y, 40, y0, 240, 31)) {
    settingsReturnPage = PAGE_HOME;
    page = PAGE_SETTINGS;
    redraw();
    return;
  }
}

void handlePlayerCountTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    goHome();
    return;
  }

  int xs[3] = {25, 120, 215};
  int ys[2] = {65, 145};

  int n = 1;

  for (int row = 0; row < 2; row++) {
    for (int col = 0; col < 3; col++) {
      if (inside(x, y, xs[col], ys[row], 80, 60)) {
        if (n == 1) {
          startSoloGame();
        } else {
          targetPlayerCount = n;
          page = PAGE_MULTIPLAYER_CHOICE;
          redraw();
        }

        return;
      }

      n++;
    }
  }
}

void handleMultiplayerChoiceTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = PAGE_PLAYER_COUNT;
    redraw();
    return;
  }

  if (inside(x, y, 35, 72, 250, 58)) {
    beginHostGame(targetPlayerCount, 0);
    return;
  }

  if (inside(x, y, 35, 150, 250, 58)) {
    clearDiscovery();
    page = PAGE_JOIN_BROWSER;
    redraw();
    return;
  }
}

void handleLobbyTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    leaveCurrentGame();
    return;
  }

  if (isHost &&
      occupiedCount() == targetPlayerCount &&
      inside(x, y, 95, 210, 130, 25)) {
    sendStartGame();
    page = PAGE_GAME;
    redraw();
    return;
  }
}

void handleJoinBrowserTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = PAGE_MULTIPLAYER_CHOICE;
    redraw();
    return;
  }

  int shown = 0;

  for (int i = 0; i < MAX_DISCOVERED_GAMES; i++) {
    if (!discovered[i].valid) continue;

    int y0 = 58 + shown * 54;

    if (inside(x, y, 15, y0, 290, 46)) {
      joinDiscoveredGame(i);
      return;
    }

    shown++;
  }
}

void handleGameTouch(int x, int y) {
  if (mySlot < 0) return;

  if (inside(x, y, 0, 0, 65, 45)) {
    page = PAGE_POISON;
    redraw();
    return;
  }

  if (inside(x, y, 65, 0, 190, 45)) {
    page = PAGE_MENU;
    redraw();
    return;
  }

  if (inside(x, y, 255, 0, 65, 45)) {
    page = PAGE_TAX;
    redraw();
    return;
  }

  if (inside(x, y, 8, 54, 68, 64)) {
    holdAction = HOLD_LIFE_MINUS;
    holdStartedAt = millis();
    lastHoldRepeatAt = holdStartedAt;
    changeMyLife(-1);
    return;
  }

  if (inside(x, y, 244, 54, 68, 64)) {
    holdAction = HOLD_LIFE_PLUS;
    holdStartedAt = millis();
    lastHoldRepeatAt = holdStartedAt;
    changeMyLife(1);
    return;
  }

  if (!soloMode) {
    int slot = tappedOpponentCard(x, y, false);

    if (slot >= 0) {
      selectedPlayer = slot;
      page = PAGE_COMMANDER;
      redraw();
      return;
    }
  }
}

void handleCommanderTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
    redraw();
    return;
  }

  if (myPlayerEliminated()) return;

  int delta = 0;

  if (inside(x, y, 5, 100, 72, 47)) delta = -5;
  else if (inside(x, y, 83, 100, 72, 47)) delta = -1;
  else if (inside(x, y, 161, 100, 72, 47)) delta = 1;
  else if (inside(x, y, 239, 100, 72, 47)) delta = 5;

  if (delta != 0) adjustCommanderDamage(delta);
}

void handleMenuTouch(int x, int y) {
  if (inside(x, y, 45, 42, 230, 34)) {
    page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
    redraw();
    return;
  }

  if (inside(x, y, 45, 82, 230, 34)) {
    if (gameActive && !soloMode && targetPlayerCount >= 2) {
      selectedPod = firstEmptyPodSlot();

      if (selectedPod < 0) {
        page = PAGE_PODS;
        redraw();
      } else {
        beginEditName(true);
      }
    }
    return;
  }

  if (inside(x, y, 45, 122, 230, 34)) {
    settingsReturnPage = PAGE_MENU;
    page = PAGE_SETTINGS;
    redraw();
    return;
  }

  if (inside(x, y, 45, 162, 230, 34)) {
    page = PAGE_NEW_GAME_CONFIRM;
    redraw();
    return;
  }

  if (inside(x, y, 45, 202, 230, 34)) {
    leaveCurrentGame();
    return;
  }
}

void handleSettingsTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = settingsReturnPage;
    redraw();
    return;
  }

  if (inside(x, y, 35, 55, 250, 34)) {
    beginEditName(false);
    return;
  }

  if (inside(x, y, 35, 96, 250, 34)) {
    page = PAGE_SETTINGS_COLOR;
    redraw();
    return;
  }

  if (inside(x, y, 35, 137, 250, 34)) {
    page = PAGE_SETTINGS_BRIGHTNESS;
    redraw();
    return;
  }

  if (inside(x, y, 35, 178, 120, 34)) {
    page = PAGE_ABOUT;
    redraw();
    return;
  }

  if (inside(x, y, 165, 178, 120, 34)) {
    page = PAGE_FACTORY_RESET_CONFIRM;
    redraw();
    return;
  }
}

void handleNameEditorTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = editingPodName ? PAGE_MENU : PAGE_SETTINGS;
    redraw();
    return;
  }

  const char* rows[] = {
    "ABCDEFG",
    "HIJKLMN",
    "OPQRSTU",
    "VWXYZ<-"
  };

  int y0 = 78;

  for (int row = 0; row < 4; row++) {
    int len = strlen(rows[row]);

    for (int col = 0; col < len; col++) {
      int bx = 9 + col * 44;
      int by = y0 + row * 36;

      if (!inside(x, y, bx, by, 38, 30)) continue;

      char c = rows[row][col];

      if (row == 3 && col == 5) {
        backspaceEdit();
      } else if (row == 3 && col == 6) {
        // No action - reserved.
      } else {
        appendEditChar(c);
      }

      return;
    }
  }

  if (inside(x, y, 80, 220, 160, 18)) {
    finishNameEdit();
    return;
  }
}

void handleColorTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    page = PAGE_SETTINGS;
    redraw();
    return;
  }

  for (int i = 0; i < COLOR_COUNT; i++) {
    int col = i % 2;
    int row = i / 2;

    int bx = col == 0 ? 20 : 165;
    int by = 48 + row * 37;

    if (inside(x, y, bx, by, 135, 30)) {
      profile.colorIndex = i;

      if (mySlot >= 0 && mySlot < MAX_PLAYERS &&
          players[mySlot].deviceId == myDeviceId) {
        players[mySlot].colorIndex = i;
        if (!soloMode) sendMyState();
      }

      saveAll();
      redraw();
      return;
    }
  }
}

void handleBrightnessTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    saveAll();
    page = PAGE_SETTINGS;
    redraw();
    return;
  }

  if (inside(x, y, 35, 145, 100, 55)) {
    int b = max(10, (int)profile.brightness - 10);
    setBrightness(b);
    saveAll();
    redraw();
    return;
  }

  if (inside(x, y, 185, 145, 100, 55)) {
    int b = min(100, (int)profile.brightness + 10);
    setBrightness(b);
    saveAll();
    redraw();
    return;
  }
}

void handlePodsTouch(int x, int y) {
  if (inside(x, y, 5, 5, 55, 28)) {
    goHome();
    return;
  }

  for (int i = 0; i < MAX_PODS; i++) {
    int y0 = 54 + i * 58;

    if (!pods[i].valid) continue;

    if (inside(x, y, 205, y0 + 7, 50, 34)) {
      launchSavedPod(i);
      return;
    }

    if (inside(x, y, 260, y0 + 7, 40, 34)) {
      selectedPod = i;
      page = PAGE_POD_DELETE_CONFIRM;
      redraw();
      return;
    }
  }
}

void handleEliminatedTouch(int x, int y) {
  if (inside(x, y, 250, 4, 65, 28)) {
    page = PAGE_MENU;
    redraw();
    return;
  }

  if (inside(x, y, 90, 52, 140, 48)) {
    reviveMe();
    page = PAGE_GAME;
    redraw();
    return;
  }

  int slot = tappedOpponentCard(x, y, true);

  if (slot >= 0) {
    selectedPlayer = slot;
    page = PAGE_COMMANDER;
    redraw();
    return;
  }
}

void handleTouchDown(int x, int y) {
  holdAction = HOLD_NONE;
  changedDuringPress = false;

  switch (page) {
    case PAGE_HOME:
      handleHomeTouch(x, y);
      break;

    case PAGE_PLAYER_COUNT:
      handlePlayerCountTouch(x, y);
      break;

    case PAGE_MULTIPLAYER_CHOICE:
      handleMultiplayerChoiceTouch(x, y);
      break;

    case PAGE_CREATE_LOBBY:
      handleLobbyTouch(x, y);
      break;

    case PAGE_JOIN_BROWSER:
      handleJoinBrowserTouch(x, y);
      break;

    case PAGE_GAME:
      handleGameTouch(x, y);
      break;

    case PAGE_COMMANDER:
      handleCommanderTouch(x, y);
      break;

    case PAGE_POISON:
      if (inside(x, y, 5, 5, 55, 28)) {
        page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
        redraw();
      }
      else if (inside(x, y, 40, 160, 100, 60)) {
        adjustPoison(-1);
      }
      else if (inside(x, y, 180, 160, 100, 60)) {
        adjustPoison(1);
      }
      break;

    case PAGE_TAX:
      if (inside(x, y, 5, 5, 55, 28)) {
        page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
        redraw();
      }
      else if (inside(x, y, 40, 160, 100, 60)) {
        adjustTax(-2);
      }
      else if (inside(x, y, 180, 160, 100, 60)) {
        adjustTax(2);
      }
      break;

    case PAGE_MENU:
      handleMenuTouch(x, y);
      break;

    case PAGE_NEW_GAME_CONFIRM:
      if (inside(x, y, 35, 170, 110, 55)) {
        page = myPlayerEliminated() ? PAGE_ELIMINATED : PAGE_GAME;
        redraw();
      }
      else if (inside(x, y, 175, 170, 110, 55)) {
        resetCurrentGame();
      }
      break;

    case PAGE_SETTINGS:
      handleSettingsTouch(x, y);
      break;

    case PAGE_SETTINGS_NAME:
      handleNameEditorTouch(x, y);
      break;

    case PAGE_SETTINGS_COLOR:
      handleColorTouch(x, y);
      break;

    case PAGE_SETTINGS_BRIGHTNESS:
      handleBrightnessTouch(x, y);
      break;

    case PAGE_PODS:
      handlePodsTouch(x, y);
      break;

    case PAGE_POD_DELETE_CONFIRM:
      if (inside(x, y, 35, 170, 110, 55)) {
        page = PAGE_PODS;
        redraw();
      }
      else if (inside(x, y, 175, 170, 110, 55)) {
        if (selectedPod >= 0 && selectedPod < MAX_PODS) {
          clearPod(pods[selectedPod]);
          saveAll();
        }

        selectedPod = -1;
        page = PAGE_PODS;
        redraw();
      }
      break;

    case PAGE_ABOUT:
      if (inside(x, y, 5, 5, 55, 28)) {
        page = PAGE_SETTINGS;
        redraw();
      }
      break;

    case PAGE_FACTORY_RESET_CONFIRM:
      if (inside(x, y, 35, 170, 110, 55)) {
        page = PAGE_SETTINGS;
        redraw();
      }
      else if (inside(x, y, 175, 170, 110, 55)) {
        prefs.clear();
        initializeFreshSave();
        setBrightness(profile.brightness);
        goHome();
      }
      break;

    case PAGE_ELIMINATED:
      handleEliminatedTouch(x, y);
      break;
  }
}

// ============================================================
// HOLD REPEAT
// ============================================================

void processHold() {
  if (holdAction == HOLD_NONE) return;
  if (page != PAGE_GAME) return;
  if (myPlayerEliminated()) return;

  unsigned long now = millis();

  if (now - holdStartedAt < HOLD_DELAY_MS) return;
  if (now - lastHoldRepeatAt < HOLD_REPEAT_MS) return;

  lastHoldRepeatAt = now;

  if (holdAction == HOLD_LIFE_MINUS) changeMyLife(-1);
  else if (holdAction == HOLD_LIFE_PLUS) changeMyLife(1);
}

// ============================================================
// FLICKER-REDUCED NETWORK UI REFRESH
// ============================================================

void serviceUiChanges() {
  if (discoveryChanged) {
    discoveryChanged = false;

    if (page == PAGE_JOIN_BROWSER) {
      drawJoinBrowserScreen();
    }
  }

  if (rosterChanged) {
    rosterChanged = false;

    if (page == PAGE_CREATE_LOBBY ||
        page == PAGE_GAME ||
        page == PAGE_ELIMINATED) {
      redraw();
    }
  }

  if (remoteStateChanged) {
    remoteStateChanged = false;

    if (page == PAGE_GAME) {
      // Only redraw opponent area instead of whole screen.
      drawOpponentArea();
      drawMainHeader();
    }
    else if (page == PAGE_COMMANDER) {
      drawCommanderScreen();
    }
    else if (page == PAGE_ELIMINATED) {
      drawEliminatedScreen();
    }
  }
}

// ============================================================
// SETUP
// ============================================================

void setup() {
  Serial.begin(115200);

  pinMode(BACKLIGHT_PIN, OUTPUT);

  display.init();
  display.setRotation(1);
  display.fillScreen(TFT_BLACK);

  pinMode(TOUCH_RST, OUTPUT);
  digitalWrite(TOUCH_RST, LOW);
  delay(10);
  digitalWrite(TOUCH_RST, HIGH);
  delay(100);

  Wire.begin(TOUCH_SDA, TOUCH_SCL);

  prefs.begin("cmdr9", false);
  loadAll();

  setBrightness(profile.brightness);

  myDeviceId = makeDeviceId();

  rxQueue = xQueueCreate(12, sizeof(NetPacket));
  podRxQueue = xQueueCreate(3, sizeof(PodPacket));

  initEspNow();

  // Always boot to HOME.
  // If a game snapshot exists, HOME shows RESUME GAME.
  page = PAGE_HOME;
  redraw();

  Serial.println("Commander Counter v9.5 Commercial Beta Ready");
}

// ============================================================
// LOOP
// ============================================================

void loop() {
  processRxQueues();
  updateNetworkTimers();
  serviceUiChanges();
  updateLifePopupTimer();

  // No timer-based whole-screen redraws.
  // Joining clients still retry without repainting the screen.
  static unsigned long lastJoinRetry = 0;

  if (page == PAGE_CREATE_LOBBY &&
      !isHost &&
      mySlot < 0 &&
      gameActive &&
      millis() - lastJoinRetry > 700) {
    lastJoinRetry = millis();
    sendJoinRequest(sessionId);
  }

  int x, y;
  bool fingerDown = readTouch(x, y);

  if (fingerDown && !fingerWasDown) {
    handleTouchDown(x, y);
  }

  if (fingerDown && fingerWasDown) {
    processHold();
  }

  if (!fingerDown && fingerWasDown) {
    if (changedDuringPress) {
      saveAll();
      changedDuringPress = false;
    }

    holdAction = HOLD_NONE;
  }

  fingerWasDown = fingerDown;

  delay(12);
}