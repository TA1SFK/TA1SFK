// ESP32-2432S028 (CYD) WiFi + BLE + klasik Bluetooth tarayici.
// Yalnizca cevredeki yayinlari listeler; hicbir cihaza baglanmaz.
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <esp32-hal-bt.h>
#include <esp_bt_device.h>
#include <esp_bt_main.h>
#include <esp_gap_ble_api.h>
#include <esp_gap_bt_api.h>

// Dokunma ters calisirsa bunlari true yap.
constexpr bool TOUCH_FLIP_X = false;
constexpr bool TOUCH_FLIP_Y = false;

constexpr int T_CLK = 25, T_MOSI = 32, T_MISO = 39, T_CS = 33;
constexpr int BOOT_BTN = 0;

enum Tab { TAB_WIFI, TAB_CHANNEL, TAB_BLE, TAB_BT, TAB_COUNT };
const char *TAB_NAMES[TAB_COUNT] = {"WiFi", "Kanal", "BLE", "BT"};

struct Device {
  char name[33];
  uint8_t addr[6];
  int rssi;
  uint8_t channel;  // yalnizca WiFi
  bool open;        // yalnizca WiFi
};

constexpr int MAX_DEV = 40;
struct DeviceList {
  Device items[MAX_DEV];
  int count = 0;
};

static DeviceList wifiList, bleList, btList;
static portMUX_TYPE listMux = portMUX_INITIALIZER_UNLOCKED;  // BT geri cagrilari ayri gorevde

static TFT_eSPI tft;
static Tab tab = TAB_WIFI;
static int page = 0;
static bool scanning = false;
static volatile bool btScanDone = false;
static unsigned long scanStarted = 0;

constexpr int TAB_H = 30, BAR_Y = 208, ROW_H = 22, ROWS = 7;

// Yazi tipinde olmayan karakterler '?' olur.
static void copyName(char *dst, const uint8_t *src, size_t len) {
  size_t n = min(len, (size_t)32);
  for (size_t i = 0; i < n; i++) dst[i] = (src[i] >= 32 && src[i] < 127) ? src[i] : '?';
  dst[n] = 0;
}

// Ayni adres tekrar gelirse gunceller. Liste doluysa yeni cihaz atlanir.
static void upsert(DeviceList &list, const uint8_t *addr, const uint8_t *name, size_t nameLen, int rssi) {
  portENTER_CRITICAL(&listMux);
  int i = 0;
  while (i < list.count && memcmp(list.items[i].addr, addr, 6) != 0) i++;
  if (i < MAX_DEV) {
    Device &d = list.items[i];
    if (i == list.count) {
      d = Device{};
      memcpy(d.addr, addr, 6);
      list.count++;
    }
    d.rssi = rssi;
    if (name && nameLen) copyName(d.name, name, nameLen);
  }
  portEXIT_CRITICAL(&listMux);
}

static DeviceList snapshot(const DeviceList &src) {
  portENTER_CRITICAL(&listMux);
  DeviceList copy = src;
  portEXIT_CRITICAL(&listMux);
  std::sort(copy.items, copy.items + copy.count,
            [](const Device &a, const Device &b) { return a.rssi > b.rssi; });
  return copy;
}

static void bleCallback(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *p) {
  if (event != ESP_GAP_BLE_SCAN_RESULT_EVT) return;
  if (p->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
    btScanDone = true;
    return;
  }
  if (p->scan_rst.search_evt != ESP_GAP_SEARCH_INQ_RES_EVT) return;
  uint8_t len = 0;
  uint8_t *name = esp_ble_resolve_adv_data(p->scan_rst.ble_adv, ESP_BLE_AD_TYPE_NAME_CMPL, &len);
  if (!name) name = esp_ble_resolve_adv_data(p->scan_rst.ble_adv, ESP_BLE_AD_TYPE_NAME_SHORT, &len);
  upsert(bleList, p->scan_rst.bda, name, len, p->scan_rst.rssi);
}

static void btCallback(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *p) {
  if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
    if (p->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) btScanDone = true;
    return;
  }
  if (event != ESP_BT_GAP_DISC_RES_EVT) return;
  int rssi = -127;
  uint8_t *name = nullptr;
  uint8_t len = 0;
  for (int i = 0; i < p->disc_res.num_prop; i++) {
    esp_bt_gap_dev_prop_t &prop = p->disc_res.prop[i];
    if (prop.type == ESP_BT_GAP_DEV_PROP_RSSI) rssi = *(int8_t *)prop.val;
    if (prop.type == ESP_BT_GAP_DEV_PROP_BDNAME) {
      name = (uint8_t *)prop.val;
      len = strnlen((char *)prop.val, prop.len);
    }
    if (prop.type == ESP_BT_GAP_DEV_PROP_EIR && !name) {
      name = esp_bt_gap_resolve_eir_data((uint8_t *)prop.val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &len);
    }
  }
  upsert(btList, p->disc_res.bda, name, len, rssi);
}

static uint16_t xptRead(uint8_t cmd) {
  for (int i = 7; i >= 0; i--) {
    digitalWrite(T_MOSI, (cmd >> i) & 1);
    digitalWrite(T_CLK, HIGH);
    delayMicroseconds(2);
    digitalWrite(T_CLK, LOW);
    delayMicroseconds(2);
  }
  uint16_t v = 0;
  for (int i = 0; i < 16; i++) {
    digitalWrite(T_CLK, HIGH);
    delayMicroseconds(2);
    digitalWrite(T_CLK, LOW);
    v = (v << 1) | digitalRead(T_MISO);
    delayMicroseconds(2);
  }
  return (v >> 3) & 0x0FFF;
}

static bool getTouch(int &x, int &y) {
  digitalWrite(T_CS, LOW);
  int z1 = xptRead(0xB0), z2 = xptRead(0xC0);
  bool pressed = z1 + 4095 - z2 > 400;
  int rawX = 0, rawY = 0;
  if (pressed) {
    xptRead(0x90);  // ilk okuma gurultulu
    rawX = xptRead(0x90);
    xptRead(0xD0);
    rawY = xptRead(0xD0);
  }
  digitalWrite(T_CS, HIGH);
  if (!pressed) return false;
  x = constrain(map(rawX, 200, 3700, 0, 319), 0, 319);
  y = constrain(map(rawY, 240, 3800, 0, 239), 0, 239);
  if (TOUCH_FLIP_X) x = 319 - x;
  if (TOUCH_FLIP_Y) y = 239 - y;
  Serial.printf("dokunma ham=%d,%d ekran=%d,%d\n", rawX, rawY, x, y);
  return true;
}

static uint16_t rssiColor(int rssi) {
  return rssi > -60 ? TFT_GREEN : rssi > -75 ? TFT_YELLOW : TFT_RED;
}

static void button(int x, int y, int w, int h, const char *label, uint16_t bg) {
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, bg);
  tft.setTextColor(TFT_WHITE, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(label, x + w / 2, y + h / 2, 2);
  tft.setTextDatum(TL_DATUM);
}

static void drawList(const DeviceList &list) {
  int pages = max(1, (list.count + ROWS - 1) / ROWS);
  page = constrain(page, 0, pages - 1);
  if (!list.count) {
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString(scanning ? "Taraniyor..." : "Cihaz bulunamadi", 8, 44, 2);
    if (tab == TAB_BT) tft.drawString("Cihaz 'gorunur' modda olmali", 8, 66, 2);
  }
  for (int r = 0; r < ROWS && page * ROWS + r < list.count; r++) {
    const Device &d = list.items[page * ROWS + r];
    int y = TAB_H + 3 + r * ROW_H;
    char label[33], info[40];
    if (d.name[0]) {
      strlcpy(label, d.name, 25);
    } else if (tab == TAB_WIFI) {
      strcpy(label, "(gizli ag)");
    } else {
      snprintf(label, sizeof label, "%02X:%02X:%02X:%02X:%02X:%02X",
               d.addr[0], d.addr[1], d.addr[2], d.addr[3], d.addr[4], d.addr[5]);
    }
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(label, 4, y + 2, 2);
    if (tab == TAB_WIFI) {
      snprintf(info, sizeof info, "K%u %s", d.channel, d.open ? "ACIK" : "");
      tft.setTextColor(TFT_CYAN, TFT_BLACK);
      tft.drawString(info, 210, y + 2, 2);
    }
    snprintf(info, sizeof info, "%d", d.rssi);
    tft.setTextColor(rssiColor(d.rssi), TFT_BLACK);
    tft.setTextDatum(TR_DATUM);
    tft.drawString(info, 316, y + 2, 2);
    tft.setTextDatum(TL_DATUM);
  }
}

// Her kanaldaki ag sayisi. Komsu kanallarin ortusmesi hesaba katilmaz.
static void drawChannels(const DeviceList &list) {
  int counts[14] = {0}, top = 1;
  for (int i = 0; i < list.count; i++) {
    int c = list.items[i].channel;
    if (c >= 1 && c <= 13) top = max(top, ++counts[c]);
  }
  for (int c = 1; c <= 13; c++) {
    int x = 4 + (c - 1) * 24, h = counts[c] * 135 / top;
    tft.fillRect(x, 188 - h, 20, h, TFT_CYAN);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.setTextDatum(TC_DATUM);
    tft.drawNumber(c, x + 10, 190, 2);
    if (counts[c]) tft.drawNumber(counts[c], x + 10, 170 - h, 2);
    tft.setTextDatum(TL_DATUM);
  }
}

static void draw() {
  static DeviceList view;
  view = snapshot(tab == TAB_BLE ? bleList : tab == TAB_BT ? btList : wifiList);
  tft.fillScreen(TFT_BLACK);
  for (int i = 0; i < TAB_COUNT; i++)
    button(i * 80, 0, 80, TAB_H, TAB_NAMES[i], i == tab ? TFT_BLUE : TFT_DARKGREY);
  if (tab == TAB_CHANNEL) drawChannels(view);
  else drawList(view);

  char status[24];
  snprintf(status, sizeof status, "%d adet", view.count);
  button(0, BAR_Y, 110, 32, scanning ? "Taraniyor..." : "TARA", scanning ? TFT_MAROON : TFT_DARKGREEN);
  button(110, BAR_Y, 90, 32, status, TFT_BLACK);
  if (tab != TAB_CHANNEL) {
    button(200, BAR_Y, 60, 32, "<", TFT_DARKGREY);
    button(260, BAR_Y, 60, 32, ">", TFT_DARKGREY);
  }
}

// Ayni anda tek tarama: WiFi ve Bluetooth ayni anteni paylasir.
static void startScan() {
  if (scanning) return;
  page = 0;
  btScanDone = false;
  portENTER_CRITICAL(&listMux);
  if (tab == TAB_BLE) bleList.count = 0;
  else if (tab == TAB_BT) btList.count = 0;
  portEXIT_CRITICAL(&listMux);

  bool ok;
  if (tab == TAB_BLE) ok = esp_ble_gap_start_scanning(6) == ESP_OK;
  else if (tab == TAB_BT) ok = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 5, 0) == ESP_OK;
  else ok = WiFi.scanNetworks(true /*async*/, true /*gizli aglar*/) != WIFI_SCAN_FAILED;

  scanning = ok;
  scanStarted = millis();
  if (!ok) Serial.println("tarama baslatilamadi");
}

static void finishScanIfDone() {
  if (!scanning) return;
  bool done = false;
  if (tab == TAB_BLE || tab == TAB_BT) {
    done = btScanDone;
  } else {
    int n = WiFi.scanComplete();
    if (n >= 0) {
      wifiList.count = min(n, MAX_DEV);
      for (int i = 0; i < wifiList.count; i++) {
        Device &d = wifiList.items[i];
        d = Device{};
        String ssid = WiFi.SSID(i);
        copyName(d.name, (const uint8_t *)ssid.c_str(), ssid.length());
        d.rssi = WiFi.RSSI(i);
        d.channel = WiFi.channel(i);
        d.open = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
      }
      WiFi.scanDelete();
      done = true;
    } else if (n == WIFI_SCAN_FAILED) {
      done = true;
    }
  }
  if (done || millis() - scanStarted > 20000) {
    scanning = false;
    draw();
  }
}

static void selectTab(Tab next) {
  if (scanning) return;  // tarama bitmeden sekme degismez
  tab = next;
  page = 0;
  const DeviceList &l = tab == TAB_BLE ? bleList : tab == TAB_BT ? btList : wifiList;
  if (!l.count) startScan();
  draw();
}

static void initBluetooth() {
  if (!btStartMode(BT_MODE_BTDM) || esp_bluedroid_init() != ESP_OK || esp_bluedroid_enable() != ESP_OK) {
    Serial.println("Bluetooth baslatilamadi");
    return;
  }
  esp_ble_gap_register_callback(bleCallback);
  esp_bt_gap_register_callback(btCallback);
  static esp_ble_scan_params_t params = {};
  params.scan_type = BLE_SCAN_TYPE_ACTIVE;  // isimler icin
  params.own_addr_type = BLE_ADDR_TYPE_PUBLIC;
  params.scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL;
  params.scan_interval = 0x50;
  params.scan_window = 0x30;
  params.scan_duplicate = BLE_SCAN_DUPLICATE_DISABLE;
  esp_ble_gap_set_scan_params(&params);
}

void setup() {
  Serial.begin(115200);
  pinMode(T_CLK, OUTPUT);
  pinMode(T_MOSI, OUTPUT);
  pinMode(T_MISO, INPUT);
  pinMode(T_CS, OUTPUT);
  digitalWrite(T_CS, HIGH);
  pinMode(BOOT_BTN, INPUT_PULLUP);

  tft.init();
  tft.setRotation(1);
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  WiFi.mode(WIFI_STA);
  initBluetooth();
  Serial.printf("bos bellek: %u\n", ESP.getFreeHeap());
  startScan();
  draw();
}

void loop() {
  static bool wasDown = false, bootWas = false;

  int x, y;
  bool down = getTouch(x, y);
  if (down && !wasDown) {
    if (y < TAB_H + 8) {
      selectTab((Tab)(x / 80));
    } else if (y >= BAR_Y - 8) {
      if (x < 110) {
        startScan();
        draw();
      } else if (x >= 200 && tab != TAB_CHANNEL) {
        page += x < 260 ? -1 : 1;
        draw();
      }
    }
  }
  wasDown = down;

  // BOOT dugmesi: dokunma ayari bozuksa sekme degistirmek icin
  bool boot = digitalRead(BOOT_BTN) == LOW;
  if (boot && !bootWas) selectTab((Tab)((tab + 1) % TAB_COUNT));
  bootWas = boot;

  finishScanIfDone();
  delay(30);
}
