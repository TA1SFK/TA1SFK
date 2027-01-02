# ESP32 CYD tarayıcı

ESP32-2432S028 (CYD) için dokunmatik WiFi / Bluetooth tarayıcı. Ek modül gerekmez.
Yalnızca çevredeki yayınları listeler, hiçbir cihaza bağlanmaz.

| Sekme | Gösterdiği |
|---|---|
| WiFi | 2.4 GHz ağlar: ad, kanal, açık ağ işareti, sinyal (dBm) |
| Kanal | Her WiFi kanalındaki ağ sayısı |
| BLE | Bluetooth Low Energy cihazları |
| BT | Görünür moddaki klasik Bluetooth cihazları |

- Sekmeye dokun: sekme değişir (liste boşsa tarama başlar).
- **TARA**: yeniden tara. **< >**: sayfa değiştir.
- **BOOT** düğmesi de sekme değiştirir (dokunma ayarı bozuksa).
- Tarama sürerken sekme değişmez. Her listede en fazla 40 cihaz tutulur.

## Otomatik bağlanma

`src/main.cpp` dosyasının başındaki `KNOWN_WIFI` ve `KNOWN_BT_DEVICES` listelerine
kendi ağının adını/şifresini veya Bluetooth cihazının adını yaz. Tarayıcı o
ağı/cihazı listede görünce otomatik bağlanmayı dener ve alt satırda durumu
("Bağlanıyor… / Bağlandı / Bağlanamadı") gösterir.

- Yalnızca buraya kendin yazdığın ağ/cihazlara bağlanır, başka hiçbirine dokunmaz.
- Şifre veya PIN aramaz/kırmaya çalışmaz — kendi şifreni kendin yazarsın.
- Bluetooth bağlantısı klasik SPP (seri port) profilini kullanır. Çoğu kulaklık/
  hoparlör A2DP kullandığından bu yöntemle bağlanmaz; OBD adaptörü veya seri
  modül gibi SPP destekleyen cihazlarda işe yarar.

## Ekran sürümü

| Ortam | Kart |
|---|---|
| `cyd2usb` (varsayılan) | USB-C + micro USB, ST7789 ekran |
| `cyd2usb_ili9341` | USB-C + micro USB, ILI9341 ekran |
| `cyd` | Tek micro USB'li eski kart |

Renkler ters, görüntü aynalı veya ekran boşsa diğer ortamı dene.

## Yükleme

VS Code + PlatformIO ile bu klasörü aç, sonra:

    pio run -e cyd2usb -t upload
    pio device monitor

Dokunma ters yöndeyse `src/main.cpp` içindeki `TOUCH_FLIP_X` / `TOUCH_FLIP_Y` değerini değiştir.
