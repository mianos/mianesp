#include <algorithm>
#include <cstring>

#include <netinet/in.h>
#include <sys/socket.h>

#include "esp_http_server.h"
#include "esp_netif.h"
#include "esp_system.h"

#include <network_provisioning/manager.h>

#include "WifiManager.h"

EventGroupHandle_t WiFiManager::wifi_event_group;
const char* WiFiManager::TAG = "WiFiManager";
WiFiManager::RebootHook WiFiManager::rebootHook_ = nullptr;

void WiFiManager::setPrepareReboot(RebootHook hook) { rebootHook_ = hook; }

void WiFiManager::prepareReboot() {
  if (rebootHook_ != nullptr) rebootHook_();
}

namespace {

constexpr char kTag[] = "WiFiManager";
constexpr char kDefaultPortalSsid[] = "wifi-setup";
constexpr char kPortalPage[] =
    "<!doctype html><meta name=viewport content=\"width=device-width,initial-scale=1\">"
    "<title>Wi-Fi setup</title>"
    "<style>body{font-family:system-ui,sans-serif;margin:1.5em;max-width:30em}"
    "input,select,button{width:100%;font-size:1.1em;padding:.5em;margin:.4em 0;box-sizing:border-box}"
    "button{font-size:1.1em;padding:.7em}.row{display:flex;gap:.6em;align-items:center}"
    ".row input{width:auto;margin:0}</style>"
    "<h2>Wi-Fi setup</h2>"
    "<form id=f>"
    "<label>Network<select id=sel><option value=\"\">scanning...</option></select></label>"
    "<label>or type a name<input id=other placeholder=\"hidden network\" autocapitalize=off autocorrect=off spellcheck=false></label>"
    "<label>Password<input id=pass type=password autocapitalize=off autocorrect=off spellcheck=false></label>"
    "<div class=row><input id=show type=checkbox><label for=show>show password</label></div>"
    "<button>Save and connect</button>"
    "</form>"
    "<p id=msg></p>"
    "<script>"
    "const sel=document.getElementById('sel'),other=document.getElementById('other'),"
    "pass=document.getElementById('pass'),show=document.getElementById('show'),msg=document.getElementById('msg');"
    "show.onchange=()=>{pass.type=show.checked?'text':'password';};"
    "function scan(){fetch('/scan').then(r=>r.json()).then(list=>{"
    "sel.innerHTML='<option value=\"\">choose a network</option>';"
    "list.forEach(a=>{const o=document.createElement('option');o.value=a.s;"
    "o.textContent=a.s+(a.r?' ('+a.r+' dBm)':'');sel.appendChild(o);});"
    "if(!list.length)sel.innerHTML='<option value=\"\">none found, type a name</option>';"
    "}).catch(()=>{sel.innerHTML='<option value=\"\">scan failed, type a name</option>';});}"
    "scan();"
    "document.getElementById('f').onsubmit=e=>{e.preventDefault();"
    "const ssid=(sel.value||other.value||'').trim();"
    "if(!ssid){msg.textContent='Choose or type a network name.';return;}"
    "msg.textContent='Saving...';"
    "fetch('/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},"
    "body:'ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass.value)})"
    ".then(r=>r.text()).then(t=>{msg.textContent=t;});};"
    "</script>";

httpd_handle_t s_portal = nullptr;
char s_portalSsid[33] = {};
char s_apSsid[33] = {};    // the name the application asked for; empty is the default
bool s_apPortal = false;  // this device wants a portal when the network fails
bool s_apNetif = false;   // the AP netif exists, so it is made only once
int s_joinFailures = 0;   // consecutive failed joins since the last address
bool s_gotIp = false;     // this boot has had an address at least once
bool s_saved = false;     // a portal save is waiting for its join to settle
bool s_closing = false;   // a close is already queued
char s_saveSsid[33] = {};
char s_savePass[65] = {};
WiFiManager::PortalHook s_portalHook = nullptr;
void* s_portalHookArg = nullptr;
// The network the portal collected, kept by the component itself. The driver's
// own copy is written when the station config changes, but a config set while the
// radio is switched to APSTA at runtime does not reliably reach flash, so the
// device came back on the old network after every reboot.
NvsStorageManager* s_storage = nullptr;
constexpr char kSsidKey[] = "wifi_ssid";
constexpr char kPassKey[] = "wifi_pass";
// ESP-IDF retries a few seconds apart, so this is about a minute of a network
// that is not there rather than one dropped packet. Without it a device whose
// router was replaced, whose password changed or which was carried out of range
// retries forever and can only be recovered over a cable.
constexpr int kPortalAfterFailures = 20;

// The portal and an application's own server share the one port, so the
// application is told before the portal binds it and again once it is gone.
void notifyPortal(bool open) {
  if (s_portalHook != nullptr) s_portalHook(open, s_portalHookArg);
}

int hexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 0;
}

// Reads one url-encoded form field into out; false when it is absent or empty.
bool formValue(const char* body, int len, const char* key, char* out, size_t outLen) {
  const size_t keyLen = strlen(key);
  const char* p = nullptr;
  for (int i = 0; i + static_cast<int>(keyLen) < len; ++i) {
    if ((i == 0 || body[i - 1] == '&') && strncmp(body + i, key, keyLen) == 0 && body[i + keyLen] == '=') {
      p = body + i + keyLen + 1;
      break;
    }
  }
  if (p == nullptr) return false;
  const char* end = body + len;
  for (const char* q = p; q < body + len; ++q) {
    if (*q == '&') {
      end = q;
      break;
    }
  }
  size_t o = 0;
  for (const char* q = p; q < end && o + 1 < outLen; ++q) {
    if (*q == '+') {
      out[o++] = ' ';
    } else if (*q == '%' && q + 2 < end) {
      out[o++] = static_cast<char>(hexDigit(q[1]) * 16 + hexDigit(q[2]));
      q += 2;
    } else {
      out[o++] = *q;
    }
  }
  out[o] = 0;
  return o > 0;
}

esp_err_t portalScan(httpd_req_t* req) {
  wifi_scan_config_t sc = {};
  // Both of these are too big for the server task's stack (4 KB by default): the
  // AP records alone are ~1.6 KB. The handler runs on one task at a time.
  static char out[1600];
  static wifi_ap_record_t recs[16];
  size_t o = 0;
  // snprintf returns the length it would have written, not what fitted:
  // clamp it before adding it to the offset or the next size underflows.
  auto append = [&](const char* fmt, auto&&... args) {
    if (o >= sizeof out) return;
    const int n = snprintf(out + o, sizeof out - o, fmt, args...);
    if (n > 0) o += std::min(static_cast<size_t>(n), sizeof out - o - 1);
  };
  append("[");
  uint16_t n = 0;
  if (esp_wifi_scan_start(&sc, true) == ESP_OK && esp_wifi_scan_get_ap_num(&n) == ESP_OK) {
    if (n > 16) n = 16;
    memset(recs, 0, sizeof recs);
    if (esp_wifi_scan_get_ap_records(&n, recs) == ESP_OK) {
      for (int i = 0; i < n && o < sizeof out - 80; ++i) {
        char name[33];
        size_t k = 0;
        for (; k < sizeof name - 1 && recs[i].ssid[k]; ++k) {
          const char c = static_cast<char>(recs[i].ssid[k]);
          name[k] = (c == '"' || c == '\\') ? ' ' : c;
        }
        name[k] = 0;
        if (k == 0) continue;
        append("%s{\"s\":\"%s\",\"r\":%d}", o > 1 ? "," : "", name, recs[i].rssi);
      }
    }
  }
  append("]");
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
}

esp_err_t portalPage(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html");
  // Phones happily reuse a page they fetched an hour ago; the form has to be the
  // current one every time it is opened.
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
  return httpd_resp_send(req, kPortalPage, HTTPD_RESP_USE_STRLEN);
}

// Answers every name with the access point's own address, which is what makes a
// phone decide the network needs a sign-in and open the form by itself.
void portalDns(void*) {
  const int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) {
    ESP_LOGW(kTag, "portal: no dns socket, the page must be typed in");
    vTaskDelete(nullptr);
    return;
  }
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(53);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) {
    ESP_LOGW(kTag, "portal: dns bind failed, the page must be typed in");
    close(sock);
    vTaskDelete(nullptr);
    return;
  }
  // Wake up now and then so the task can leave when the portal closes; a task
  // that sat in recvfrom forever would hold port 53 against the next portal.
  timeval tv = {};
  tv.tv_sec = 2;
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint8_t req[512];
  while (s_portal != nullptr) {
    sockaddr_in from = {};
    socklen_t fromLen = sizeof from;
    const int n = recvfrom(sock, req, sizeof req, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
    if (n < 12) continue;
    // Walk the question name to find the end of the question section.
    int q = 12;
    while (q < n && req[q] != 0) {
      if ((req[q] & 0xC0) == 0xC0) { q += 1; break; }
      q += req[q] + 1;
    }
    q += 1 + 4;  // NUL, then QTYPE and QCLASS
    if (q > n || q + 16 > static_cast<int>(sizeof req)) continue;
    uint8_t out[512];
    memcpy(out, req, q);
    out[2] = 0x81;  // response, recursion available
    out[3] = 0x80;  // no error
    out[6] = 0; out[7] = 1;  // one answer
    out[8] = 0; out[9] = 0;
    out[10] = 0; out[11] = 0;
    int o = q;
    const uint8_t answer[] = {0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
                              192, 168, 4, 1};
    memcpy(out + o, answer, sizeof answer);
    o += sizeof answer;
    sendto(sock, out, o, 0, reinterpret_cast<sockaddr*>(&from), fromLen);
  }
  close(sock);
  vTaskDelete(nullptr);
}

// Phones probe these when they join an open network; send them to the form, which
// is what makes the portal pop up by itself on most of them.
esp_err_t portalRedirect(httpd_req_t* req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  return httpd_resp_send(req, nullptr, 0);
}

// Runs off the server task: stopping the portal from inside a handler would tear
// the server down underneath the request being answered.
void portalJoinTask(void*) {
  WiFiManager::joinSavedNetwork();
  vTaskDelete(nullptr);
}

// Closing the portal from the Wi-Fi event handler deadlocks: httpd_stop waits for
// the server task, and the server task is already waiting on the event.
void portalCloseTask(void*) {
  vTaskDelay(pdMS_TO_TICKS(100));
  WiFiManager::stopPortal();
  vTaskDelete(nullptr);
}

esp_err_t portalSave(httpd_req_t* req) {
  char body[256] = {};
  const int len = httpd_req_recv(req, body, sizeof body - 1);
  if (len <= 0) return httpd_resp_send_500(req);
  char ssid[33] = {};
  char pass[65] = {};
  formValue(body, len, "pass", pass, sizeof pass);
  if (!formValue(body, len, "ssid", ssid, sizeof ssid)) {
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, "No network name. <a href=/>Try again</a>.", HTTPD_RESP_USE_STRLEN);
  }
  ESP_LOGI(kTag, "portal: joining \"%s\"", ssid);
  memcpy(s_saveSsid, ssid, sizeof s_saveSsid);
  memcpy(s_savePass, pass, sizeof s_savePass);
  s_saved = true;
  if (s_storage != nullptr) {
    s_storage->store(kSsidKey, std::string(s_saveSsid));
    s_storage->store(kPassKey, std::string(s_savePass));
  }
  httpd_resp_set_type(req, "text/html");
  const esp_err_t sent = httpd_resp_send(req, "Saved, connecting. You can close this page.", HTTPD_RESP_USE_STRLEN);
  xTaskCreate(portalJoinTask, "portal_join", 3072, nullptr, 3, nullptr);
  return sent;
}

}  // namespace

namespace {
// The name the access point offers: what the application asked for, else the
// built-in one, which is the name a printed card can rely on.
const char* portalName() { return s_apSsid[0] != 0 ? s_apSsid : kDefaultPortalSsid; }
}  // namespace

const char* WiFiManager::portalSsid() { return s_portalSsid; }

bool WiFiManager::portalActive() { return s_portal != nullptr; }

void WiFiManager::setPortalHook(PortalHook hook, void* arg) {
  s_portalHook = hook;
  s_portalHookArg = arg;
}

// AP config for the setup access point, shared by the boot path and the
// reconnect fallback. The mode must already be AP or APSTA.
void WiFiManager::configurePortalAp() {
  if (!s_apNetif) {
    esp_netif_create_default_wifi_ap();
    s_apNetif = true;
  }
  wifi_config_t ap = {};
  const char* name = portalName();
  const size_t apNameLen = std::min(strlen(name), sizeof ap.ap.ssid);
  memcpy(ap.ap.ssid, name, apNameLen);
  ap.ap.ssid_len = static_cast<uint8_t>(apNameLen);
  ap.ap.channel = 6;
  ap.ap.max_connection = 4;
  ap.ap.authmode = WIFI_AUTH_OPEN;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
  // memcpy and an explicit terminator: strncpy into a 33-byte buffer whose
  // source can also be 32 bytes is the one copy GCC cannot prove terminated,
  // and this project builds with -Werror.
  const size_t nameLen = std::min(strlen(name), sizeof s_portalSsid - 1);
  memcpy(s_portalSsid, name, nameLen);
  s_portalSsid[nameLen] = 0;
}

// Runs off the event task: switching mode from inside the handler restarts the
// driver underneath it.
void WiFiManager::portalFallbackTask(void*) {
  ESP_LOGW("WiFiManager", "portal: %d failed joins, opening \"%s\"", kPortalAfterFailures, portalName());
  if (esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
    ESP_LOGW("WiFiManager", "portal: could not switch to APSTA");
    vTaskDelete(nullptr);
    return;
  }
  configurePortalAp();
  startPortal();
  // The mode change restarts the station; ask again for the join that was in
  // progress, so the device keeps trying while the portal waits.
  esp_wifi_connect();
  vTaskDelete(nullptr);
}

void WiFiManager::startPortal() {
  if (s_portal) return;
  // Before the server is started: an application listening on port 80 has to
  // close first, or this httpd_start finds the port taken and the portal never
  // answers -- which on the reconnect fallback is a device with no way back in.
  notifyPortal(true);
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.lru_purge_enable = true;
  cfg.max_uri_handlers = 6;
  cfg.stack_size = 6144;
  if (httpd_start(&s_portal, &cfg) != ESP_OK) {
    ESP_LOGW(TAG, "portal: httpd failed, ESP-Touch only");
    s_portal = nullptr;
    notifyPortal(false);
    return;
  }
  const httpd_uri_t page = {.uri = "/", .method = HTTP_GET, .handler = portalPage, .user_ctx = nullptr};
  const httpd_uri_t save = {.uri = "/save", .method = HTTP_POST, .handler = portalSave, .user_ctx = nullptr};
  const httpd_uri_t scan = {.uri = "/scan", .method = HTTP_GET, .handler = portalScan, .user_ctx = nullptr};
  const httpd_uri_t g204 = {.uri = "/generate_204", .method = HTTP_GET, .handler = portalRedirect, .user_ctx = nullptr};
  const httpd_uri_t apple = {.uri = "/hotspot-detect.html", .method = HTTP_GET, .handler = portalRedirect, .user_ctx = nullptr};
  httpd_register_uri_handler(s_portal, &page);
  httpd_register_uri_handler(s_portal, &save);
  httpd_register_uri_handler(s_portal, &scan);
  httpd_register_uri_handler(s_portal, &g204);
  httpd_register_uri_handler(s_portal, &apple);
  xTaskCreate(portalDns, "portal_dns", 3072, nullptr, 3, nullptr);
  ESP_LOGI(TAG, "portal: join \"%s\", the sign-in page opens by itself", s_portalSsid);
}

void WiFiManager::stopPortal() {
  s_closing = false;
  if (!s_portal) return;
  httpd_stop(s_portal);
  s_portal = nullptr;
  s_portalSsid[0] = 0;
  // Drop the access point and leave the station to the join in progress.
  esp_wifi_set_mode(WIFI_MODE_STA);
  ESP_LOGI(TAG, "portal: closed");
  notifyPortal(false);
}

void WiFiManager::joinSavedNetwork() {
  // The access point goes first. In APSTA the station is pinned to the AP's
  // channel, so a network on another channel cannot associate while the portal is
  // up; closing it also frees port 80 for the application.
  stopPortal();
  wifi_config_t sta = {};
  memcpy(sta.sta.ssid, s_saveSsid,
         std::min(strnlen(s_saveSsid, sizeof s_saveSsid), sizeof sta.sta.ssid - 1));
  memcpy(sta.sta.password, s_savePass,
         std::min(strnlen(s_savePass, sizeof s_savePass), sizeof sta.sta.password - 1));
  // A zeroed config asks for no protection threshold and no protected management
  // frames. An access point running WPA2/WPA3 mixed then completes association
  // and drops the four-way handshake, which reads as a wrong password on a
  // network whose password is right. These are the values IDF's own connect
  // example uses.
  sta.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
  sta.sta.pmf_cfg.capable = true;
  sta.sta.pmf_cfg.required = false;
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
  esp_wifi_disconnect();
  esp_wifi_connect();
  // Long enough for the association, DHCP and the driver's own NVS write. A
  // restart before that write loses the credentials the form just collected, and
  // the device goes back to the network it was told to leave.
  vTaskDelay(pdMS_TO_TICKS(8000));
  if (s_gotIp) {
    ESP_LOGI(kTag, "portal: joined, staying up");
    return;
  }
  ESP_LOGW(kTag, "portal: no address 8 s after saving, restarting");
  prepareReboot();
  esp_restart();
}

WiFiManager::WiFiManager(NvsStorageManager& storageManager,
                         esp_event_handler_t eventHandler,
                         void* eventHandlerArg,
                         bool clear_settings,
                         bool ap_portal,
                         const char* portal_ssid) : storageManager(storageManager) {
    // Recorded before the constructor reaches startPortal(): on a device with no
    // credentials the access point is configured inside this call.
    if (portal_ssid != nullptr && portal_ssid[0] != 0) {
        if (strlen(portal_ssid) > sizeof s_apSsid - 1) {
            ESP_LOGW(TAG, "portal name is longer than %d bytes, truncated",
                     static_cast<int>(sizeof s_apSsid - 1));
        }
        const size_t keep = std::min(strlen(portal_ssid), sizeof s_apSsid - 1);
        memcpy(s_apSsid, portal_ssid, keep);
        s_apSsid[keep] = 0;
    }
    if (clear_settings) {
        clear();
    }
    ESP_ERROR_CHECK(esp_netif_init());
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_event_loop_create_default());

	// netid not used by me in wifi, only for ethernet.
    //esp_netif_t* netif = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_sta();

    // Load and set hostname from NVS if available
    std::string savedHostname;
    if (loadHostname(savedHostname)) {
        ESP_LOGI(TAG, "Loaded saved hostname: %s", savedHostname.c_str());
        setHostname(savedHostname.c_str());
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Registered here, before esp_wifi_start() below: STA_START fires from that
    // call, and the branch that starts ESP-Touch hangs off it. The reshaping for
    // the portal dropped these three lines, which quietly made the whole
    // ESP-Touch path dead code on this branch.
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &localEventHandler, this));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &localEventHandler, this));
    ESP_ERROR_CHECK(esp_event_handler_register(SC_EVENT, ESP_EVENT_ANY_ID, &localEventHandler, this));
    if (eventHandler != nullptr) {
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, eventHandler, eventHandlerArg));
    }

    s_storage = &storageManager;
    std::string storedSsid, storedPass;
    const bool haveOwn = storageManager.retrieve(kSsidKey, storedSsid) && !storedSsid.empty() &&
                         storageManager.retrieve(kPassKey, storedPass);

    // The portal only makes sense while there are no credentials, and it needs
    // APSTA from the start: changing mode once the driver is running restarts it
    // and aborts an ESP-Touch attempt in progress.
    wifi_config_t sta = {};
    const bool haveSsid = haveOwn ||
        (esp_wifi_get_config(WIFI_IF_STA, &sta) == ESP_OK && sta.sta.ssid[0] != 0);
    const bool portal = ap_portal && !haveSsid;
    s_apPortal = ap_portal;
    if (portal) {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
        configurePortalAp();
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }

    // After the mode: the driver rejects a station config while it is still in
    // WIFI_MODE_NULL, and an ESP_ERROR_CHECK there is a boot loop with a blinking
    // panel rather than a diagnostic.
    if (haveOwn) {
        wifi_config_t own = {};
        memcpy(own.sta.ssid, storedSsid.data(),
               std::min(storedSsid.size(), sizeof own.sta.ssid - 1));
        memcpy(own.sta.password, storedPass.data(),
               std::min(storedPass.size(), sizeof own.sta.password - 1));
        own.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        own.sta.pmf_cfg.capable = true;
        const esp_err_t applied = esp_wifi_set_config(WIFI_IF_STA, &own);
        if (applied == ESP_OK) {
            ESP_LOGI(TAG, "credentials from NVS: \"%s\"", storedSsid.c_str());
        } else {
            ESP_LOGW(TAG, "stored credentials not applied: %s", esp_err_to_name(applied));
        }
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    if (portal) {
        startPortal();
    }
}

WiFiManager::~WiFiManager() {
    stopPortal();
    vEventGroupDelete(wifi_event_group);
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &localEventHandler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &localEventHandler);
    esp_event_handler_unregister(SC_EVENT, ESP_EVENT_ANY_ID, &localEventHandler);
    esp_wifi_stop();
    esp_wifi_deinit();
}


void WiFiManager::setHostname(const char* hostname) {
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        ESP_ERROR_CHECK(esp_netif_set_hostname(netif, hostname));
        ESP_LOGI(TAG, "Hostname set to: %s", hostname);
    } else {
        ESP_LOGE(TAG, "Failed to set hostname, network interface not found.");
    }
}



void WiFiManager::localEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    // Correctly cast the arg to WiFiManager* to use instance methods
    WiFiManager* instance = static_cast<WiFiManager*>(arg);

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "INTO WIFI START EVENT");
        bool provisioned = false;
        ESP_ERROR_CHECK(network_prov_mgr_is_wifi_provisioned(&provisioned));
        // One provisioning mechanism at a time. A board that boots into the
        // portal already has its access point up, and the ESP-Touch sniffer
        // competes for the radio and dies on the mode change the portal makes
        // when its form is saved. Stored credentials need neither: the flag above
        // is only ever read and reset, so it does not mean what its name says.
        wifi_config_t sta_cfg = {};
        const bool haveCreds = esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK &&
                               sta_cfg.sta.ssid[0] != 0;
        // s_apPortal, not portalActive(): the access point is opened after
        // esp_wifi_start() returns, and this handler can run before that call
        // has come back - the event task outranks app_main. On a board that
        // chose the portal, that race is the sniffer starting anyway.
        if (!s_apPortal && !provisioned && !haveCreds && !portalActive()) {
            ESP_LOGI(TAG, "Not provisioned");
            xTaskCreate(smartConfigTask, "smartConfigTask", 4096, NULL, 3, NULL);
        } else {
            ESP_LOGI(TAG, "%s",
                     s_apPortal ? "Portal device: ESP-Touch left off" : "Already provisioned");
            wifi_config_t stored = {};
            if (esp_wifi_get_config(WIFI_IF_STA, &stored) == ESP_OK) {
                ESP_LOGI(TAG, "stored network: \"%.32s\"", reinterpret_cast<char*>(stored.sta.ssid));
            }

            // Use instance to access loadHostname
            std::string savedHostname;
            if (instance->loadHostname(savedHostname)) {
                ESP_LOGI(TAG, "Loaded saved hostname: %s", savedHostname.c_str());
                instance->setHostname(savedHostname.c_str());
            }

            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        esp_wifi_connect();
        xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
        if (s_apPortal && s_portal == nullptr && ++s_joinFailures >= kPortalAfterFailures) {
            s_joinFailures = 0;
            xTaskCreate(portalFallbackTask, "portal_fallback", 3072, nullptr, 3, nullptr);
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        s_joinFailures = 0;
        s_gotIp = true;
        xEventGroupSetBits(wifi_event_group, CONNECTED_BIT);
        // Credentials arrived by one route or another; the portal has done its job.
        // A save has already closed it, and switching mode from this handler while
        // the driver is mid-join is what lost the settings.
        if (!s_saved && s_portal && !s_closing) {
            s_closing = true;
            xTaskCreate(portalCloseTask, "portal_close", 3072, nullptr, 3, nullptr);
        }
    } else if (event_base == SC_EVENT && event_id == SC_EVENT_SCAN_DONE) {
        ESP_LOGI(TAG, "Scan done");
    } else if (event_base == SC_EVENT && event_id == SC_EVENT_FOUND_CHANNEL) {
        ESP_LOGI(TAG, "Found channel");
    } else if (event_base == SC_EVENT && event_id == SC_EVENT_GOT_SSID_PSWD) {
        ESP_LOGI(TAG, "Got SSID and password");

        auto* evt = (smartconfig_event_got_ssid_pswd_t*)event_data;

        wifi_config_t wifi_config{};
        memset(&wifi_config, 0, sizeof(wifi_config));

        // Copy SSID and Password safely
        memcpy(wifi_config.sta.ssid, evt->ssid, sizeof(wifi_config.sta.ssid));
        memcpy(wifi_config.sta.password, evt->password, sizeof(wifi_config.sta.password));

        ESP_LOGI(TAG, "SSID: %.32s", (char*)wifi_config.sta.ssid);

#ifdef CONFIG_SET_MAC_ADDRESS_OF_TARGET_AP
        wifi_config.sta.bssid_set = evt->bssid_set;
        if (wifi_config.sta.bssid_set) {
            memcpy(wifi_config.sta.bssid, evt->bssid, sizeof(wifi_config.sta.bssid));
            ESP_LOGI(TAG, "Target AP MAC Address: " MACSTR, MAC2STR(evt->bssid));
        }
#endif

        // Extract reserved data if using ESP-Touch V2
        if (evt->type == SC_TYPE_ESPTOUCH_V2) {
            uint8_t rvd_data[33] = {0};  // Buffer for reserved data (e.g., hostname)

            ESP_ERROR_CHECK(esp_smartconfig_get_rvd_data(rvd_data, sizeof(rvd_data)));

            char hostname[33] = {0};  // Hostname buffer (max 32 chars + null terminator)
            memcpy(hostname, rvd_data, sizeof(hostname) - 1);
            hostname[sizeof(hostname) - 1] = '\0';
            if (hostname[0] != '\0') {
                ESP_LOGI(TAG, "Hostname received: %s", hostname);
                instance->setHostname(hostname);
                instance->saveHostname(hostname);
            } else {
                ESP_LOGI(TAG, "Hostname field empty, keeping existing hostname");
            }
        }

        ESP_ERROR_CHECK(esp_wifi_disconnect());  // Disconnect if already connected
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        ESP_ERROR_CHECK(esp_wifi_connect());  // Connect to the Wi-Fi network

    } else if (event_base == SC_EVENT && event_id == SC_EVENT_SEND_ACK_DONE) {
        xEventGroupSetBits(wifi_event_group, ESPTOUCH_DONE_BIT);
    }
}


void WiFiManager::smartConfigTask(void* param) {
    // Enable ESP-Touch V2 for custom data support
    ESP_ERROR_CHECK(esp_smartconfig_set_type(SC_TYPE_ESPTOUCH_V2));

    smartconfig_start_config_t cfg = SMARTCONFIG_START_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_smartconfig_start(&cfg));

    while (1) {
        EventBits_t uxBits = xEventGroupWaitBits(
            wifi_event_group, CONNECTED_BIT | ESPTOUCH_DONE_BIT,
            pdTRUE, pdFALSE, portMAX_DELAY);

        if (uxBits & CONNECTED_BIT) {
            ESP_LOGI(TAG, "WiFi Connected to AP");
        }
        if (uxBits & ESPTOUCH_DONE_BIT) {
            ESP_LOGI(TAG, "SmartConfig complete");
            esp_smartconfig_stop();
            vTaskDelete(NULL);
        }
    }
}

void WiFiManager::clear() {
	if (s_storage != nullptr) {
		s_storage->store(kSsidKey, std::string());
		s_storage->store(kPassKey, std::string());
	}
	// The driver keeps its own copy of the station config in nvs.net80211, and
	// resetting the provisioning record does not touch it: without this the board
	// reboots still holding the old network and rejoins it, so "clear Wi-Fi"
	// clears nothing and the portal never appears.
	esp_wifi_restore();
	network_prov_mgr_reset_wifi_provisioning();
	ESP_LOGI(TAG, "WiFi credentials cleared.");
	prepareReboot();
	esp_restart();
}

bool WiFiManager::saveHostname(const std::string& hostname) {
    return storageManager.store("hostname", hostname);
}

bool WiFiManager::loadHostname(std::string& hostname) {
    return storageManager.retrieve("hostname", hostname);
}

void WiFiManager::configSetHostName(std::string& hostname) {
	setHostname(hostname.c_str()); 
	saveHostname(hostname);
}
