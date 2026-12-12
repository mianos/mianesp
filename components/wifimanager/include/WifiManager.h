#pragma once

#include <string>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_smartconfig.h"

#include "NvsStorageManager.h"

// Wi-Fi bring-up with two ways to be told the credentials, on a device that has
// none yet:
//
//   ESP-Touch   the existing SmartConfig flow, started when the board does not
//               use a portal, has no stored network and no provisioning record.
//   AP portal   an open access point with a small form, opened instead when
//               ap_portal is set. The two never run together: one radio, and the
//               portal's switch back to STA mode would abort a sniffer mid-attempt.
//
// The portal exists because ESP-Touch is marginal on boards whose display
// saturates the radio for the second it takes to hand the credentials over.
class WiFiManager {
public:
    // Called immediately before a restart. A board that straps its boot pin to
    // something else (a display line, a relay) needs the hardware put in a state
    // where the reset boots normally; the component has no business knowing
    // which board that is.
    using RebootHook = void (*)();
    static void setPrepareReboot(RebootHook hook);

    // Called when the setup portal opens and again when it closes, from the task
    // that did it (never from the Wi-Fi event handler). An application that
    // listens on port 80 has to give it up for the portal and take it back
    // afterwards: the two bind the same port, so whichever starts second fails.
    // A hook registered after the constructor misses a portal that came up with
    // the boot; check portalActive() once, then rely on this.
    using PortalHook = void (*)(bool open, void* arg);
    static void setPortalHook(PortalHook hook, void* arg);

    WiFiManager(NvsStorageManager& storageManager,
				esp_event_handler_t eventHandler=nullptr,
				void* eventHandlerArg = nullptr,
				bool clear_settings=false,
				bool ap_portal=false,
				// The access point's name, or nullptr for the built-in one. It is
				// per product: a clock's portal must not appear on a phone as the
				// monitor's, and vice versa.
				const char* portal_ssid=nullptr);
    ~WiFiManager();
	void clear();
	void configSetHostName(std::string& hostname);
	// The access point the portal offers, empty unless it is running.
	static const char* portalSsid();
	// True while that access point is up, whether from boot or the reconnect fallback.
	static bool portalActive();
	// Drops the access point and joins the network the portal form collected.
	static void joinSavedNetwork();
	// Closes the access point. Not from the Wi-Fi event handler: httpd_stop there
	// waits on the server task, which is how the device deadlocked.
	static void stopPortal();
private:
    static void localEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void smartConfigTask(void* param);

	static void setHostname(const char* hostname);
	static void prepareReboot();
	static void startPortal();
	// Brings the access point up on a device that already has credentials, after
	// the stored network has refused a run of joins: otherwise a moved router or
	// a changed password leaves the device retrying forever with no way back in.
	static void portalFallbackTask(void* param);
	static void configurePortalAp();

    NvsStorageManager& storageManager; 
    static EventGroupHandle_t wifi_event_group;
    static constexpr int CONNECTED_BIT = BIT0;
    static constexpr int ESPTOUCH_DONE_BIT = BIT1;
    static const char* TAG;
	static RebootHook rebootHook_;
	bool saveHostname(const std::string& hostname);
	bool loadHostname(std::string& hostname);
};
