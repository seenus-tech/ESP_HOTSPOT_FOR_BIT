#include <Arduino.h>

#if defined(ESP32)
  #include <WiFi.h>
  #include <HTTPClient.h>
  #if ESP_ARDUINO_VERSION_MAJOR < 3
    #error "Hotspot sharing needs ESP32 Arduino core 3.0 or newer."
  #endif
  constexpr int STATUS_LED_PIN = 2;
  constexpr uint8_t LED_ON_STATE = HIGH;
  constexpr uint8_t LED_OFF_STATE = LOW;
#elif defined(ESP8266)
  #include <ESP8266WiFi.h>
  #include <ESP8266HTTPClient.h>
  #include <WiFiClient.h>
  #include <lwip/napt.h>
  #if !LWIP_FEATURES || LWIP_IPV6
    #error "Set Tools > lwIP Variant to 'v2 Higher Bandwidth' (not 'no features', not IPv6)."
  #endif
  constexpr int STATUS_LED_PIN = LED_BUILTIN; // D4 / GPIO2 on NodeMCU 1.0
  constexpr uint8_t LED_ON_STATE = LOW;       // Active-low onboard LED
  constexpr uint8_t LED_OFF_STATE = HIGH;
#else
  #error "This sketch targets ESP8266 or ESP32 only."
#endif

// -------------------------------
// Wi-Fi & Portal Config
// -------------------------------
const char* WIFI_SSID     = "WIFI PROVIDER";
const char* WIFI_PASSWORD = "POSSWORD"; // Leave "" or nullptr for open Wi-Fi

const char* PORTAL_BASE_URL  = "http://172.16.0.200:2280/";
const char* DELETE_AUTH_URL  = "http://172.16.0.200:2280/cportal/ip/del_old_session_by_auth.php";
const char* FINAL_DELETE_URL = "http://172.16.0.200:2280/submit/del_old_user_session.php";
const char* LOGIN_URL        = "http://172.16.0.200:2280/submit/user_login.php";

const char* PORTAL_USERNAME  = "USER ID";
const char* PORTAL_PASSWORD  = "POSSWORD";

// Your own hotspot
const char* AP_SSID     = "My-ESP-Hotspot";
const char* AP_PASSWORD = "ChangeMe@2026"; // At least 8 characters

// Timing (non-blocking)
const unsigned long LED_BLINK_INTERVAL_MS  = 150;   // Active TX/RX blink pace
const unsigned long WIFI_CHECK_INTERVAL_MS = 15000; // Check Wi-Fi + portal session every 15s
const unsigned long ACTIVITY_HOLD_MS       = 1500;  // Keep blinking briefly after TX/RX

String sessionCookie = "";
bool sessionLoggedIn = false;
bool ledState = false;
unsigned long lastBlinkMs = 0;
unsigned long lastWiFiCheckMs = 0;
unsigned long lastTrafficMs = 0;
bool hotspotStarted = false;

void setStatusLed(bool on) {
  ledState = on;
  digitalWrite(STATUS_LED_PIN, on ? LED_ON_STATE : LED_OFF_STATE);
}

void noteTrafficActivity() {
  lastTrafficMs = millis();
}

bool hasRecentTraffic() {
  return (millis() - lastTrafficMs) <= ACTIVITY_HOLD_MS;
}

void updateStatusLed() {
  if (WiFi.status() != WL_CONNECTED || !sessionLoggedIn || !hasRecentTraffic()) {
    setStatusLed(false);
    return;
  }

  unsigned long now = millis();
  if (now - lastBlinkMs >= LED_BLINK_INTERVAL_MS) {
    lastBlinkMs = now;
    setStatusLed(!ledState);
  }
}

String urlEncode(const String& str) {
  String encoded = "";
  char buf[4];
  for (size_t i = 0; i < str.length(); i++) {
    uint8_t c = static_cast<uint8_t>(str[i]);
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += static_cast<char>(c);
    } else if (c == ' ') {
      encoded += '+';
    } else {
      snprintf(buf, sizeof(buf), "%%%02X", c);
      encoded += buf;
    }
  }
  return encoded;
}

void storeCookieIfPresent(HTTPClient& http) {
  if (http.hasHeader("Set-Cookie")) {
    String raw = http.header("Set-Cookie");
    int semi = raw.indexOf(';');
    sessionCookie = (semi > 0) ? raw.substring(0, semi) : raw;
    sessionCookie.trim();
  }
}

void configureClient(HTTPClient& http, WiFiClient& client, const char* url, const char* referer) {
  http.setTimeout(5000);
  http.setUserAgent("Mozilla/5.0");
  http.begin(client, url);
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  if (referer && referer[0] != '\0') {
    http.addHeader("Referer", referer);
  }
  if (sessionCookie.length() > 0) {
    http.addHeader("Cookie", sessionCookie);
  }
}

void connectWiFi() {
  WiFi.mode(WIFI_STA); // The hotspot is added later by startHotspot()
  if (WIFI_PASSWORD != nullptr && WIFI_PASSWORD[0] != '\0') {
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  } else {
    WiFi.begin(WIFI_SSID);
  }

  Serial.print("Connecting to Wi-Fi");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) {
    delay(500);
    Serial.print(".");
    yield();
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("Connected. IP: %s | RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    sessionLoggedIn = false;
    setStatusLed(false);
    Serial.println("Wi-Fi connection timed out.");
  }
}

// Starts the hotspot and forwards its traffic through the Wi-Fi link (NAT)
void startHotspot() {
  if (hotspotStarted || WiFi.status() != WL_CONNECTED) return;

  IPAddress apIP(192, 168, 4, 1);
  IPAddress mask(255, 255, 255, 0);

#if defined(ESP32)
  IPAddress leaseStart(192, 168, 4, 2);
  bool ok = WiFi.AP.begin() &&
            WiFi.AP.config(apIP, apIP, mask, leaseStart, WiFi.dnsIP()) &&
            WiFi.AP.create(AP_SSID, AP_PASSWORD) &&
            WiFi.AP.enableNAPT(true);
#else
  // Give hotspot devices the same DNS server the college Wi-Fi gave us
  WiFi.softAPDhcpServer().setDns(WiFi.dnsIP(0));
  bool ok = WiFi.softAPConfig(apIP, apIP, mask) &&
            WiFi.softAP(AP_SSID, AP_PASSWORD) &&
            ip_napt_init(512, 32) == ERR_OK &&
            ip_napt_enable_no(SOFTAP_IF, 1) == ERR_OK;
#endif

  hotspotStarted = ok;
  if (ok) {
    Serial.printf("Hotspot \"%s\" is up.\n", AP_SSID);
  } else {
    Serial.println("Hotspot failed to start.");
  }
}

bool checkInternet() {
  if (WiFi.status() != WL_CONNECTED) {
    sessionLoggedIn = false;
    return false;
  }

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(4000);
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

  if (!http.begin(client, "http://connectivitycheck.gstatic.com/generate_204")) {
    Serial.println("Internet check: begin() failed.");
    sessionLoggedIn = false;
    return false;
  }

  int code = http.GET();
  http.end();

  if (code == 204) {
    noteTrafficActivity(); // Sent request + received 204 response
    sessionLoggedIn = true;
    Serial.println("Internet check: ONLINE / LOGGED IN (HTTP 204).");
    return true;
  }
  if (code == 301 || code == 302) {
    noteTrafficActivity(); // Received portal redirect
    sessionLoggedIn = false;
    Serial.printf("Internet check: LOGGED OUT / CAPTIVE PORTAL (HTTP %d).\n", code);
    return false;
  }
  if (code > 0) {
    noteTrafficActivity(); // Received HTTP response
    sessionLoggedIn = false;
    Serial.printf("Internet check: BLOCKED OR PORTAL PAGE (HTTP %d).\n", code);
    return false;
  }

  sessionLoggedIn = false;
  Serial.printf("Internet check: OFFLINE (%s).\n", http.errorToString(code).c_str());
  return false;
}

bool deleteOldSession() {
  WiFiClient client;
  HTTPClient http;

  Serial.println("Step 1: Loading auth deletion page...");
  const char* cookieHeaders[] = {"Set-Cookie"};
  http.collectHeaders(cookieHeaders, 1);
  http.setTimeout(5000);
  http.setUserAgent("Mozilla/5.0");
  http.begin(client, DELETE_AUTH_URL);

  int code1 = http.GET();
  if (code1 <= 0) {
    Serial.printf("Auth GET failed: %s\n", http.errorToString(code1).c_str());
    http.end();
    return false;
  }
  noteTrafficActivity();
  Serial.printf("Auth page status: %d\n", code1);
  storeCookieIfPresent(http);
  http.end();

  Serial.println("Step 2: Submitting old session deletion...");
  String postData = "pcomp=" + urlEncode("hotspot") +
                    "&usrname=" + urlEncode(PORTAL_USERNAME) +
                    "&newpasswd=" + urlEncode(PORTAL_PASSWORD);

  HTTPClient httpPost;
  configureClient(httpPost, client, FINAL_DELETE_URL, DELETE_AUTH_URL);
  int code2 = httpPost.POST(postData);
  if (code2 <= 0) {
    Serial.printf("Delete POST failed: %s\n", httpPost.errorToString(code2).c_str());
    httpPost.end();
    return false;
  }
  noteTrafficActivity();

  String body = httpPost.getString();
  httpPost.end();

  String lower = body;
  lower.toLowerCase();
  if (code2 == 200 &&
      (lower.indexOf("deleted") >= 0 ||
       lower.indexOf("go to login page") >= 0 ||
       lower.indexOf("removed") >= 0 ||
       lower.indexOf("cleared") >= 0 ||
       lower.indexOf("go_login") >= 0 ||
       lower.indexOf("returnback") >= 0)) {
    Serial.println("Old session step completed.");
    return true;
  }

  Serial.println("Could not confirm deletion. Body:");
  Serial.println(body);
  return false;
}

bool loginPortal() {
  WiFiClient client;
  HTTPClient http;

  Serial.println("Step 3: Logging in to portal...");
  String payload = "usrname=" + urlEncode(PORTAL_USERNAME) +
                   "&newpasswd=" + urlEncode(PORTAL_PASSWORD) +
                   "&terms=on" +
                   "&page_sid=internal" +
                   "&org_url=" + urlEncode("http://connectivitycheck.gstatic.com/generate_204");

  configureClient(http, client, LOGIN_URL, PORTAL_BASE_URL);
  int code = http.POST(payload);
  if (code <= 0) {
    Serial.printf("Login POST failed: %s\n", http.errorToString(code).c_str());
    http.end();
    return false;
  }
  noteTrafficActivity();

  String body = http.getString();
  http.end();

  String lower = body;
  lower.toLowerCase();
  if (lower.indexOf("logout") >= 0 ||
      lower.indexOf("connected") >= 0 ||
      lower.indexOf("portal_logout") >= 0 ||
      lower.indexOf("success") >= 0) {
    sessionLoggedIn = true;
    Serial.println("Logged in successfully.");
    return true;
  }

  if (lower.indexOf("concurrent") >= 0) {
    sessionLoggedIn = false;
    Serial.println("Still hitting concurrent login limit.");
    return false;
  }

  Serial.println("Login status unclear. Preview:");
  Serial.println(body.substring(0, 250));
  return false;
}

bool ensurePortalOnline() {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
    if (WiFi.status() != WL_CONNECTED) return false;
  }

  if (checkInternet()) {
    return true;
  }

  bool deleted = deleteOldSession();
  if (deleted) {
    delay(2000);
  } else {
    Serial.println("Deletion unconfirmed; trying login anyway...");
  }

  if (!loginPortal()) {
    delay(2000);
    deleteOldSession();
    delay(1000);
    loginPortal();
  }

  delay(1000);
  return checkInternet();
}

void setup() {
  Serial.begin(115200);
  pinMode(STATUS_LED_PIN, OUTPUT);
  setStatusLed(false);

  delay(300);
  Serial.println("\nBOOT OK - Running reset-triggered portal login...");

  ensurePortalOnline();
  startHotspot();
  lastWiFiCheckMs = millis();
}

void loop() {
  updateStatusLed();

  unsigned long now = millis();
  if (now - lastWiFiCheckMs >= WIFI_CHECK_INTERVAL_MS) {
    lastWiFiCheckMs = now;

    if (WiFi.status() != WL_CONNECTED) {
      sessionLoggedIn = false;
      setStatusLed(false);
      Serial.println("Wi-Fi check: DISCONNECTED - LED blinking stopped.");
      return;
    }

    Serial.printf("Wi-Fi check: CONNECTED (IP: %s | RSSI: %d dBm)\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());

    startHotspot(); // In case Wi-Fi was unavailable at boot

    // Re-verify captive-portal login state every 15s (without auto-relogging in)
    if (!checkInternet()) {
      sessionLoggedIn = false;
      setStatusLed(false);
      Serial.println("Portal check: LOGGED OUT - LED blinking stopped (press RST to re-login).");
    }
  }

  yield();
}
