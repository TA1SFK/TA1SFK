// ESP32-2432S028 (CYD) WiFi + BLE + klasik Bluetooth tarayici.
// Cevredeki yayinlari listeler; asagida KENDI yazdigin aglara/cihazlara
// bulununca otomatik baglanir. Baskasina ait aglara baglanmaya veya
// sifre/PIN bulmaya calismaz.
#include <Arduino.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <BluetoothSerial.h>
#include <esp_bt_device.h>
#include <esp_gap_ble_api.h>
#include <esp_gap_bt_api.h>
#include "lwip/netif.h"
#include "lwip/etharp.h"

// ---- BURAYI KENDINE GORE DOLDUR -------------------------------------
// Tarayici listede bu SSID'yi gorunce bu sifreyle otomatik baglanir.
// Acik (sifresiz) ag icin password yerine "" yaz.
struct WifiCred { const char *ssid; const char *password; };
static const WifiCred KNOWN_WIFI[] = {
  {"AGININ_ADI", "AGIN_SIFRESI"},
  // {"Ikinci_Agim", "ikinciSifre"},
};

// Tarayici listede bu isimde bir klasik Bluetooth (SPP) cihazi gorunce
// eslestirmeyi dener. Yalnizca SPP destekleyen cihazlarda (ör. bazi OBD
// adaptorleri, seri modulleri) calisir; cogu kulaklik/hoparlor A2DP
// kullandigindan bu sekilde baglanmaz.
static const char *KNOWN_BT_DEVICES[] = {
  "CIHAZ_ADI",
};
// ----------------------------------------------------------------------

// Dokunma ters calisirsa bunlari true yap.
constexpr bool TOUCH_FLIP_X = false;
constexpr bool TOUCH_FLIP_Y = false;

constexpr int T_CLK = 25, T_MOSI = 32, T_MISO = 39, T_CS = 33;
constexpr int BOOT_BTN = 0;

enum Tab { TAB_WIFI, TAB_CHANNEL, TAB_BLE, TAB_BT, TAB_LAN, TAB_COUNT };
const char *TAB_NAMES[TAB_COUNT] = {"WiFi", "Kanal", "BLE", "BT", "Ag"};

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
static BluetoothSerial SerialBT;
static Tab tab = TAB_WIFI;
static int page = 0;
static bool scanning = false;
static volatile bool btScanDone = false;
static unsigned long scanStarted = 0;

enum ConnState { CONN_NONE, CONN_TRYING, CONN_OK, CONN_FAIL };
static ConnState wifiConnState = CONN_NONE;
static ConnState btConnState = CONN_NONE;
static char connLabel[33] = "";
static unsigned long btConnTried = 0;

// Yerel ag (LAN) tarama: baglandigin agdaki cihazlarin IP ve MAC adresi.
// Cihaz adi genelde bulunamaz; onun yerine MAC'ten kucuk bir listeyle
// uretici tahmini yapilir (tam IEEE OUI veritabani degildir).
struct LanDevice {
  uint32_t ip;
  uint8_t mac[6];
};
constexpr int MAX_LAN = 80;
static LanDevice lanList[MAX_LAN];
static int lanCount = 0;

struct OuiEntry { uint8_t p0, p1, p2; const char *vendor; };
static const OuiEntry OUI_TABLE[] = {
  {0x24, 0x0A, 0xC4, "Espressif"}, {0x30, 0xAE, 0xA4, "Espressif"},
  {0x84, 0xCC, 0xA8, "Espressif"}, {0xAC, 0x67, 0xB2, "Espressif"},
  {0xB8, 0x27, 0xEB, "Raspberry Pi"}, {0xDC, 0xA6, 0x32, "Raspberry Pi"}, {0xE4, 0x5F, 0x01, "Raspberry Pi"},
  {0x3C, 0x06, 0x30, "Apple"}, {0xA4, 0x83, 0xE7, "Apple"}, {0xF0, 0x18, 0x98, "Apple"}, {0x68, 0x96, 0x7B, "Apple"},
  {0x5C, 0x0A, 0x5B, "Samsung"}, {0x8C, 0x71, 0xF8, "Samsung"}, {0xC8, 0x14, 0x79, "Samsung"},
  {0x78, 0x11, 0xDC, "Xiaomi"}, {0x64, 0xB4, 0x73, "Xiaomi"},
  {0x50, 0xC7, 0xBF, "TP-Link"}, {0xC4, 0x6E, 0x1F, "TP-Link"},
  {0xFC, 0x65, 0xDE, "Amazon"}, {0x74, 0xC2, 0x46, "Amazon"},
  {0x3C, 0x97, 0x0E, "Intel"}, {0x00, 0x1B, 0x63, "Apple"},
};

static const char *vendorFor(const uint8_t *mac) {
  for (auto &e : OUI_TABLE)
    if (mac[0] == e.p0 && mac[1] == e.p1 && mac[2] == e.p2) return e.vendor;
  return "Bilinmiyor";
}

// st1 (WiFi istasyon) lwIP arayuzunu kendi IP adresimizle eslestirerek buluruz.
static struct netif *findStaNetif() {
  uint32_t myIp = (uint32_t)WiFi.localIP();
  if (!myIp) return nullptr;
  for (struct netif *n = netif_list; n; n = n->next)
    if (netif_ip4_addr(n)->addr == myIp) return n;
  return nullptr;
}

// Alt agdaki (en fazla 512 adres) cihazlara ARP istegi gonderip cevap verenleri toplar.
static void scanLan() {
  lanCount = 0;
  struct netif *nif = findStaNetif();
  if (!nif) return;
  uint32_t ip = (uint32_t)WiFi.localIP();
  uint32_t mask = (uint32_t)WiFi.subnetMask();
  uint32_t network = ip & mask;
  uint32_t broadcast = network | ~mask;
  uint32_t first = ntohl(network) + 1, last = ntohl(broadcast) - 1;
  if (last < first) return;
  if (last - first > 511) last = first + 511;  // buyuk aglarda tarama suresini sinirla

  for (uint32_t h = first; h <= last; h++) {
    ip4_addr_t target;
    target.addr = htonl(h);
    if (target.addr != ip) etharp_request(nif, &target);
    if ((h - first) % 16 == 15) delay(2);  // ARP istek dalgasini yumusat
  }
  delay(700);  // cevaplarin gelmesini bekle

  for (uint32_t h = first; h <= last && lanCount < MAX_LAN; h++) {
    ip4_addr_t target;
    target.addr = htonl(h);
    if (target.addr == ip) continue;
    struct eth_addr *ethRet;
    const ip4_addr_t *ipRet;
    if (etharp_find_addr(nif, &target, &ethRet, &ipRet) >= 0) {
      LanDevice &d = lanList[lanCount++];
      d.ip = target.addr;
      memcpy(d.mac, ethRet->addr, 6);
    }
  }
  Serial.printf("LAN tarama: %d cihaz\n", lanCount);
}

constexpr int TAB_H = 30, BAR_Y = 208, ROW_H = 22, ROWS = 7;
constexpr int TAB_W = 320 / TAB_COUNT;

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

// LAN tarama sonucunu IP / MAC / tahmini uretici olarak listeler.
static void drawLan() {
  int pages = max(1, (lanCount + ROWS - 1) / ROWS);
  page = constrain(page, 0, pages - 1);
  if (!lanCount) {
    tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    tft.drawString("WiFi'ye baglaninca burada listelenir", 4, 44, 1);
  }
  for (int r = 0; r < ROWS && page * ROWS + r < lanCount; r++) {
    const LanDevice &d = lanList[page * ROWS + r];
    int y = TAB_H + 3 + r * ROW_H;
    IPAddress ip(d.ip);
    char line[64];
    snprintf(line, sizeof line, "%-15s %02X:%02X:%02X:%02X:%02X:%02X  %s",
             ip.toString().c_str(), d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5],
             vendorFor(d.mac));
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(line, 4, y + 4, 1);
  }
}

static void draw() {
  static DeviceList view;
  view = snapshot(tab == TAB_BLE ? bleList : tab == TAB_BT ? btList : wifiList);
  tft.fillScreen(TFT_BLACK);
  for (int i = 0; i < TAB_COUNT; i++)
    button(i * TAB_W, 0, TAB_W, TAB_H, TAB_NAMES[i], i == tab ? TFT_BLUE : TFT_DARKGREY);
  if (tab == TAB_CHANNEL) drawChannels(view);
  else if (tab == TAB_LAN) drawLan();
  else drawList(view);

  char status[24];
  snprintf(status, sizeof status, "%d adet", tab == TAB_LAN ? lanCount : view.count);
  button(0, BAR_Y, 110, 32, scanning ? "Taraniyor..." : "TARA", scanning ? TFT_MAROON : TFT_DARKGREEN);
  button(110, BAR_Y, 90, 32, status, TFT_BLACK);
  if (tab != TAB_CHANNEL) {
    button(200, BAR_Y, 60, 32, "<", TFT_DARKGREY);
    button(260, BAR_Y, 60, 32, ">", TFT_DARKGREY);
  }

  // Alt satir: otomatik baglanma durumu (bilinen ag/cihaz varsa).
  ConnState cs = tab == TAB_BT ? btConnState : tab == TAB_WIFI ? wifiConnState : CONN_NONE;
  if (cs != CONN_NONE) {
    const char *msg = cs == CONN_TRYING ? "Baglaniyor: " : cs == CONN_OK ? "Baglandi: " : "Baglanamadi: ";
    uint16_t col = cs == CONN_OK ? TFT_GREEN : cs == CONN_FAIL ? TFT_RED : TFT_YELLOW;
    char line[56];
    if (cs == CONN_OK && tab == TAB_WIFI) {
      snprintf(line, sizeof line, "%s%s (%s)", msg, connLabel, WiFi.localIP().toString().c_str());
    } else {
      snprintf(line, sizeof line, "%s%s", msg, connLabel);
    }
    tft.fillRect(0, BAR_Y - 20, 320, 18, TFT_BLACK);
    tft.setTextColor(col, TFT_BLACK);
    tft.drawString(line, 4, BAR_Y - 18, 1);
  }
}

// Taranan WiFi listesinde bilinen bir ag varsa, sifresiyle baglanmayi dener.
static void tryAutoConnectWifi() {
  if (wifiConnState == CONN_TRYING || WiFi.status() == WL_CONNECTED) return;
  for (int i = 0; i < wifiList.count; i++) {
    for (auto &k : KNOWN_WIFI) {
      if (!k.ssid[0] || strcmp(wifiList.items[i].name, k.ssid) != 0) continue;
      Serial.printf("Biliniyor, baglaniliyor: %s\n", k.ssid);
      strlcpy(connLabel, k.ssid, sizeof connLabel);
      wifiConnState = CONN_TRYING;
      WiFi.begin(k.ssid, k.password[0] ? k.password : nullptr);
      return;
    }
  }
}

// Taranan klasik Bluetooth listesinde bilinen bir cihaz varsa SPP baglantisi dener.
// Yalnizca seri port (SPP) profili destekleyen cihazlarda calisir.
static void tryAutoConnectBt() {
  if (btConnState == CONN_TRYING || SerialBT.connected()) return;
  for (int i = 0; i < btList.count; i++) {
    for (const char *name : KNOWN_BT_DEVICES) {
      if (!name[0] || strcmp(btList.items[i].name, name) != 0) continue;
      Serial.printf("Biliniyor, eslestiriliyor: %s\n", name);
      strlcpy(connLabel, name, sizeof connLabel);
      btConnState = CONN_TRYING;
      btConnTried = millis();
      uint8_t addr[6];
      memcpy(addr, btList.items[i].addr, 6);
      SerialBT.connect(addr);  // geri donusu loop() icinde kontrol edilir
      return;
    }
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
      tryAutoConnectWifi();
    } else if (n == WIFI_SCAN_FAILED) {
      done = true;
    }
  }
  if (tab == TAB_BT && done) tryAutoConnectBt();
  if (done || millis() - scanStarted > 20000) {
    scanning = false;
    draw();
  }
}

static void selectTab(Tab next) {
  if (scanning) return;  // tarama bitmeden sekme degismez
  tab = next;
  page = 0;
  if (tab == TAB_LAN) {
    if (!lanCount) scanLan();
  } else {
    const DeviceList &l = tab == TAB_BLE ? bleList : tab == TAB_BT ? btList : wifiList;
    if (!l.count) startScan();
  }
  draw();
}

static void initBluetooth() {
  // SerialBT.begin() hem klasik hem BLE denetleyicisini (BTDM) baslatir;
  // SPP baglantisini da bu nesne uzerinden kuracagiz.
  if (!SerialBT.begin("ESP32-Tarayici")) {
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
      selectTab((Tab)(x / TAB_W));
    } else if (y >= BAR_Y - 8) {
      if (x < 110) {
        if (tab == TAB_LAN) scanLan();
        else startScan();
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

  // WiFi baglanti sonucunu izle.
  if (wifiConnState == CONN_TRYING) {
    wl_status_t s = WiFi.status();
    if (s == WL_CONNECTED) {
      wifiConnState = CONN_OK;
      scanLan();  // baglanir baglanmaz agdaki cihazlari tara
      if (tab == TAB_WIFI || tab == TAB_LAN) draw();
    } else if (s == WL_CONNECT_FAILED || s == WL_NO_SSID_AVAIL || s == WL_DISCONNECTED) {
      wifiConnState = CONN_FAIL;
      if (tab == TAB_WIFI) draw();
    }
  }
  // BT SPP baglanti sonucunu izle (connect() engelleyici calisir, sonuc burada okunur).
  if (btConnState == CONN_TRYING) {
    if (SerialBT.connected()) {
      btConnState = CONN_OK;
      if (tab == TAB_BT) draw();
    } else if (millis() - btConnTried > 12000) {
      btConnState = CONN_FAIL;
      if (tab == TAB_BT) draw();
    }
  }

  finishScanIfDone();
  delay(30);
}
