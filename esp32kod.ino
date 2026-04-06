#include <WiFi.h>
#include <WiFiManager.h>
#include <FirebaseESP32.h>
#include <Preferences.h>

// ================= FIREBASE =================
// sem potom doplnim realne udaje lokalne, nie do public repa
#define API_KEY         "YOUR_API_KEY"
#define DATABASE_URL    "YOUR_DATABASE_URL"
#define USER_EMAIL      "YOUR_DEVICE_EMAIL"
#define USER_PASSWORD   "YOUR_DEVICE_PASSWORD"
#define DEVICE_ID       "esp32-001"

// ================= PINY =================
static const int PIN_RELAY        = 23;   // rele pre cerpadlo
static const int PIN_LED_PUMP     = 25;   // ledka ked bezi cerpadlo
static const int PIN_LED_WIFI     = 26;   // ledka wifi stavu
static const int PIN_WIFI_RESET   = 18;   // tlacidlo na reset / novu wifi
static const int PIN_FORCE_SW     = 32;   // manualny force prepínac
static const int PIN_FLOAT        = 33;   // senzor hladiny vody
static const int PIN_MOIST        = 34;   // senzor vlhkosti pody

// ================= LOGIKA =================
static const bool RELAY_ACTIVE_LOW = true;              // moje rele sa spina v LOW
static const bool FLOAT_HIGH_MEANS_WATER_OK = true;    // HIGH = voda je OK
static const int FORCE_SWITCH_ACTIVE_LEVEL = LOW;      // force rezim aktivny pri LOW

// ================= KALIBRÁCIA VLHKOSTI =================
// raw hodnoty zo senzora
int dryRaw = 3000;   // sucha poda / vzduch
int wetRaw = 1300;   // mokra poda

// ================= TIMING =================
const unsigned long STATUS_INTERVAL_MS     = 2000;
const unsigned long MOIST_INTERVAL_MS      = 3000;
const unsigned long FIREBASE_SYNC_MS       = 1500;
const unsigned long WIFI_RETRY_MS          = 10000;
const unsigned long WIFI_RESET_HOLD_MS     = 3000;
const unsigned long BTN_DEBOUNCE_MS        = 40;

// AUTO rezim
const unsigned long AUTO_PULSE_MS = 2000;   // ako dlho pustit cerpadlo
const unsigned long AUTO_SOAK_MS  = 8000;   // pauza aby voda stihla nasiaknut
const int AUTO_HYSTERESIS = 2;              // aby cerpadlo necvakalo stale dokola

// ================= FIREBASE =================
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig config;
FirebaseJson json;

// ================= PREFERENCES =================
Preferences prefs;

// ================= PATHS =================
String basePath     = String("devices/") + DEVICE_ID + "/";
String desiredPath  = basePath + "desired/";
String reportedPath = basePath + "reported/";

// ================= OFFLINE CONFIG =================
// toto sa uklada lokalne do esp32
bool cfgAutoEnabled = false;
int  cfgTargetMoisture = 45;
int  cfgManualDurationMs = 4000;

// ================= STAV =================
enum SystemMode {
  MODE_IDLE,
  MODE_MANUAL,
  MODE_AUTO,
  MODE_FORCE
};

SystemMode currentMode = MODE_IDLE;

bool pumpOn = false;
bool waterOk = true;
int moistRaw = 0;
int moistPct = 0;

unsigned long pumpStopAt = 0;
unsigned long autoNextCheckAt = 0;

unsigned long lastStatusMs = 0;
unsigned long lastMoistMs = 0;
unsigned long lastFirebaseSyncMs = 0;
unsigned long lastWifiRetryMs = 0;

bool firebaseStarted = false;

// pre zistenie ci sa wifi znovu pripojila
bool lastWifiOk = false;
bool forceFirebaseReload = false;

// pre debounce a podrzanie tlacidla na wifi reset
bool lastWifiBtnState = HIGH;
unsigned long lastWifiBtnChangeMs = 0;
unsigned long wifiBtnPressStart = 0;

// =====================================================

String modeToString(SystemMode m) {
  switch (m) {
    case MODE_MANUAL: return "MANUAL";
    case MODE_AUTO:   return "AUTO";
    case MODE_FORCE:  return "FORCE";
    default:          return "IDLE";
  }
}

// zapis do rele podla toho ci je active low alebo nie
void relayWrite(bool on) {
  if (RELAY_ACTIVE_LOW) {
    digitalWrite(PIN_RELAY, on ? LOW : HIGH);
  } else {
    digitalWrite(PIN_RELAY, on ? HIGH : LOW);
  }
}

// centralne zapinanie/vypinanie cerpadla
void pumpSet(bool on) {
  pumpOn = on;
  relayWrite(on);
  digitalWrite(PIN_LED_PUMP, on ? HIGH : LOW);

  // ak je wifi a firebase, hned poslem stav
  if (WiFi.status() == WL_CONNECTED && Firebase.ready()) {
    Firebase.setBool(fbdo, reportedPath + "pumpOn", on);
  }
}

// spriemerovanie viacerych merani zo senzora
int readMoistRawAvg(int samples = 20) {
  long sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(PIN_MOIST);
    delay(5);
  }
  return (int)(sum / samples);
}

// prepocet raw hodnoty na percenta
int moisturePercent(int raw) {
  if (dryRaw == wetRaw) return 0;

  long pct;
  if (dryRaw > wetRaw) {
    pct = map(raw, dryRaw, wetRaw, 0, 100);
  } else {
    pct = map(raw, dryRaw, wetRaw, 100, 0);
  }

  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int)pct;
}

// kontrola ci je vo nadrzke dost vody
bool isWaterOk() {
  int state = digitalRead(PIN_FLOAT);
  return FLOAT_HIGH_MEANS_WATER_OK ? (state == HIGH) : (state == LOW);
}

// kontrola force prepínaca
bool isForceSwitchOn() {
  return digitalRead(PIN_FORCE_SW) == FORCE_SWITCH_ACTIVE_LEVEL;
}

// ulozenie nastaveni do internej pamate
void saveConfigToPrefs() {
  prefs.putBool("autoEnabled", cfgAutoEnabled);
  prefs.putInt("targetMoisture", cfgTargetMoisture);
  prefs.putInt("manualDurationMs", cfgManualDurationMs);
}

// nacitanie poslednych ulozenych nastaveni
void loadConfigFromPrefs() {
  cfgAutoEnabled = prefs.getBool("autoEnabled", false);
  cfgTargetMoisture = prefs.getInt("targetMoisture", 45);
  cfgManualDurationMs = prefs.getInt("manualDurationMs", 4000);

  cfgTargetMoisture = constrain(cfgTargetMoisture, 0, 100);
  cfgManualDurationMs = constrain(cfgManualDurationMs, 200, 20000);
}

// nacitanie celeho desired naraz z firebase
bool loadConfigFromFirebase() {
  if (!(WiFi.status() == WL_CONNECTED && Firebase.ready())) return false;

  if (!Firebase.getJSON(fbdo, desiredPath)) {
    Serial.print("getJSON desired FAIL: ");
    Serial.println(fbdo.errorReason());
    return false;
  }

  FirebaseJsonData result;
  bool changed = false;

  if (fbdo.jsonObject().get(result, "autoEnabled") && result.success) {
    bool v = result.boolValue;
    if (v != cfgAutoEnabled) {
      cfgAutoEnabled = v;
      changed = true;
      Serial.print("Firebase autoEnabled = ");
      Serial.println(cfgAutoEnabled ? "true" : "false");
    }
  }

  if (fbdo.jsonObject().get(result, "targetMoisture") && result.success) {
    int v = constrain(result.intValue, 0, 100);
    if (v != cfgTargetMoisture) {
      cfgTargetMoisture = v;
      changed = true;
      Serial.print("Firebase targetMoisture = ");
      Serial.println(cfgTargetMoisture);
    }
  }

  if (fbdo.jsonObject().get(result, "manualDurationMs") && result.success) {
    int v = constrain(result.intValue, 200, 20000);
    if (v != cfgManualDurationMs) {
      cfgManualDurationMs = v;
      changed = true;
      Serial.print("Firebase manualDurationMs = ");
      Serial.println(cfgManualDurationMs);
    }
  }

  if (changed) {
    saveConfigToPrefs();
  }

  return true;
}

// odoslanie aktualneho stavu do firebase
void reportStatusOnline(const String& fault) {
  if (!(WiFi.status() == WL_CONNECTED && Firebase.ready())) return;

  Firebase.setBool(fbdo, reportedPath + "online", true);
  Firebase.setTimestamp(fbdo, reportedPath + "lastSeen");
  Firebase.setBool(fbdo, reportedPath + "pumpOn", pumpOn);
  Firebase.setInt(fbdo, reportedPath + "moistureRaw", moistRaw);
  Firebase.setInt(fbdo, reportedPath + "moisturePct", moistPct);
  Firebase.setBool(fbdo, reportedPath + "waterOk", waterOk);
  Firebase.setString(fbdo, reportedPath + "fault", fault);
  Firebase.setString(fbdo, reportedPath + "mode", modeToString(currentMode));
}

// inicializacia firebase po pripojeni na wifi
void setupFirebase() {
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
  auth.user.email = USER_EMAIL;
  auth.user.password = USER_PASSWORD;

  Firebase.reconnectWiFi(true);
  Firebase.begin(&config, &auth);
}

// pokus o pripojenie na uz ulozenu wifi
void startWifiFromStored() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin();
}

// config portal ked chcem zadat novu wifi
void startConfigPortalForNewWifi() {
  WiFi.disconnect(true, true);
  delay(300);

  WiFiManager wm;
  wm.setConfigPortalTimeout(180);

  bool ok = wm.startConfigPortal("Irrigation-ESP32-Setup");

  if (ok) {
    firebaseStarted = false;
    forceFirebaseReload = true;
  }
}

// tlacidlo treba podrzat par sekund, aby sa omylom nespustilo
void handleWifiResetButton() {
  bool nowState = digitalRead(PIN_WIFI_RESET);
  unsigned long now = millis();

  if (nowState != lastWifiBtnState) {
    lastWifiBtnChangeMs = now;
    lastWifiBtnState = nowState;
  }

  if ((now - lastWifiBtnChangeMs) < BTN_DEBOUNCE_MS) return;

  if (nowState == LOW && wifiBtnPressStart == 0) {
    wifiBtnPressStart = now;
  }

  if (nowState == LOW && wifiBtnPressStart != 0) {
    if ((now - wifiBtnPressStart) >= WIFI_RESET_HOLD_MS) {
      wifiBtnPressStart = 0;
      startConfigPortalForNewWifi();
    }
  }

  if (nowState == HIGH) {
    wifiBtnPressStart = 0;
  }
}

// pravidelny pokus o reconnect ked wifi vypadne
void tryReconnectWifi() {
  unsigned long now = millis();

  if (WiFi.status() == WL_CONNECTED) return;
  if (now - lastWifiRetryMs < WIFI_RETRY_MS) return;

  lastWifiRetryMs = now;
  WiFi.reconnect();
}

// vynulovanie auto rezimu
void stopAutoModeNow() {
  if (currentMode == MODE_AUTO) {
    pumpSet(false);
  }
  pumpStopAt = 0;
  autoNextCheckAt = 0;
  currentMode = MODE_IDLE;
}

void setup() {
  Serial.begin(115200);

  // fail-safe: po starte nech je rele vypnute
  pinMode(PIN_RELAY, OUTPUT);
  if (RELAY_ACTIVE_LOW) {
    digitalWrite(PIN_RELAY, HIGH);
  } else {
    digitalWrite(PIN_RELAY, LOW);
  }

  pinMode(PIN_LED_PUMP, OUTPUT);
  pinMode(PIN_LED_WIFI, OUTPUT);
  digitalWrite(PIN_LED_PUMP, LOW);
  digitalWrite(PIN_LED_WIFI, LOW);

  pinMode(PIN_WIFI_RESET, INPUT_PULLUP);
  pinMode(PIN_FORCE_SW, INPUT_PULLUP);
  pinMode(PIN_FLOAT, INPUT_PULLUP);

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  prefs.begin("irrigation", false);
  loadConfigFromPrefs();

  Serial.println("=== START ===");
  Serial.print("Loaded autoEnabled: ");
  Serial.println(cfgAutoEnabled ? "true" : "false");
  Serial.print("Loaded targetMoisture: ");
  Serial.println(cfgTargetMoisture);
  Serial.print("Loaded manualDurationMs: ");
  Serial.println(cfgManualDurationMs);

  startWifiFromStored();
}

void loop() {
  handleWifiResetButton();

  unsigned long now = millis();

  bool wifiOk = (WiFi.status() == WL_CONNECTED);
  digitalWrite(PIN_LED_WIFI, wifiOk ? HIGH : LOW);

  // wifi spadla -> skusam reconnect
  if (!wifiOk) {
    tryReconnectWifi();
    firebaseStarted = false;
  }

  // wifi sa znovu chytila -> firebase nacitat odznova
  if (wifiOk && !lastWifiOk) {
    Serial.println("WiFi reconnected -> force Firebase reinit + reload");
    firebaseStarted = false;
    forceFirebaseReload = true;
  }

  // ked uz je wifi, spustim firebase
  if (wifiOk && !firebaseStarted) {
    Serial.println("Initializing Firebase...");
    setupFirebase();
    firebaseStarted = true;
  }

  lastWifiOk = wifiOk;

  // ===== senzory bezia stale =====
  waterOk = isWaterOk();

  if (now - lastMoistMs >= MOIST_INTERVAL_MS) {
    lastMoistMs = now;
    moistRaw = readMoistRawAvg();
    moistPct = moisturePercent(moistRaw);

    Serial.print("Moist raw: ");
    Serial.print(moistRaw);
    Serial.print(" | Moist %: ");
    Serial.println(moistPct);
  }

  // ===== force rezim funguje vzdy, aj offline =====
  if (isForceSwitchOn()) {
    currentMode = MODE_FORCE;

    if (waterOk) {
      pumpSet(true);
    } else {
      pumpSet(false);
    }

    pumpStopAt = 0;
    autoNextCheckAt = 0;

    if (wifiOk && Firebase.ready()) {
      reportStatusOnline(waterOk ? "OK" : "LOW_WATER");
    }

    delay(80);
    return;
  } else {
    if (currentMode == MODE_FORCE) {
      pumpSet(false);
      pumpStopAt = 0;
      autoNextCheckAt = 0;
      currentMode = MODE_IDLE;
    }
  }

  // ===== ochrana pri nizkej hladine vody =====
  if (!waterOk) {
    pumpSet(false);
    pumpStopAt = 0;
    autoNextCheckAt = 0;
    currentMode = MODE_IDLE;

    if (wifiOk && Firebase.ready()) {
      Firebase.setBool(fbdo, desiredPath + "pumpManual", false);
      reportStatusOnline("LOW_WATER");
    }

    delay(100);
    return;
  }

  // ===== sync nastaveni z firebase =====
  if (wifiOk && Firebase.ready()) {
    if (forceFirebaseReload || now - lastFirebaseSyncMs >= FIREBASE_SYNC_MS) {
      lastFirebaseSyncMs = now;
      bool ok = loadConfigFromFirebase();
      if (ok) {
        forceFirebaseReload = false;
      }
    }

    if (now - lastStatusMs >= STATUS_INTERVAL_MS) {
      lastStatusMs = now;
      reportStatusOnline("OK");
    }
  }

  // ===== ak je auto vypnute, hned zastavit auto logiku =====
  if (!cfgAutoEnabled) {
    if (currentMode == MODE_AUTO || autoNextCheckAt != 0) {
      Serial.println("AUTO disabled -> stop auto mode now");
      stopAutoModeNow();

      if (wifiOk && Firebase.ready()) {
        reportStatusOnline("OK");
      }
    }
  }

  // ===== stop cerpadla po uplynuti casu =====
  if (pumpOn && pumpStopAt > 0 && (long)(now - pumpStopAt) >= 0) {
    pumpSet(false);
    pumpStopAt = 0;

    if (currentMode == MODE_MANUAL) {
      currentMode = MODE_IDLE;
    } else if (currentMode == MODE_AUTO) {
      autoNextCheckAt = now + AUTO_SOAK_MS;
    }
  }

  // ===== manualny jednorazovy pulse z appky =====
  if (!pumpOn && wifiOk && Firebase.ready()) {
    if (Firebase.getBool(fbdo, desiredPath + "pumpManual")) {
      bool pumpManual = fbdo.boolData();

      if (pumpManual) {
        Firebase.setBool(fbdo, desiredPath + "pumpManual", false);
        delay(50);

        pumpSet(true);
        pumpStopAt = now + (unsigned long)cfgManualDurationMs;
        currentMode = MODE_MANUAL;
        autoNextCheckAt = 0;

        reportStatusOnline("OK");
        delay(80);
        return;
      }
    }
  }

  // ===== auto rezim funguje aj ked nie je internet =====
  if (cfgAutoEnabled == true) {
    if (!pumpOn) {
      bool canCheckNow = (autoNextCheckAt == 0 || (long)(now - autoNextCheckAt) >= 0);

      if (canCheckNow) {
        // hysterezia aby sa cerpadlo nespustalo pri kazdom malom vykyve
        if (moistPct < (cfgTargetMoisture - AUTO_HYSTERESIS)) {
          pumpSet(true);
          pumpStopAt = now + AUTO_PULSE_MS;
          currentMode = MODE_AUTO;
          autoNextCheckAt = 0;

          if (wifiOk && Firebase.ready()) {
            reportStatusOnline("OK");
          }

          delay(80);
          return;
        } else {
          currentMode = MODE_IDLE;
          autoNextCheckAt = 0;
        }
      }
    }
  }

  delay(120);
}
