#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include "JsonWrapper.h"

using HandlerFunc = std::function<esp_err_t(class MqttClient*, const std::string&, const JsonWrapper&, void*)>;

struct HandlerBinding {
    std::string subscriptionTopic;
    std::regex matchPattern;
    HandlerFunc handler;
    void* context;  // Use void* for context
};

class MqttClient {
public:
    std::string sensorName;
    // Retained "Online"/"Offline" on tele/<sensorName>/LWT; the broker sends
    // "Offline" when the connection dies. Skipped if the caller set its own will.
    std::string statusTopic;

    MqttClient(esp_mqtt_client_config_t& mqtt_cfg, std::string sensorName);
    ~MqttClient();

    void start();
    // Waits for the first connection. Returns false if timeoutMs elapses first;
    // portMAX_DELAY waits until connected.
    bool wait_for_connection(uint32_t timeoutMs = portMAX_DELAY);

    // Non-blocking: queues the message for a publisher task, which owns the
    // MQTT calls. At most kMaxQueued messages wait while disconnected; the
    // oldest is dropped beyond that. QoS is preserved through the queue.
    void publish(std::string topic, std::string data, int qos = 0);
    void subscribe(std::string topic);

    // pattern is matched against the whole incoming topic as a std::regex.
    void registerHandler(const std::string topic, const std::regex pattern, HandlerFunc handler, void* context);
    // Exact-topic convenience: escapes the topic before compiling the regex.
    void registerExactHandler(const std::string topic, HandlerFunc handler, void* context);

private:
    struct QueuedMessage {
        std::string topic;
        std::string data;
        int qos;
    };

    // While disconnected we buffer a *bounded* number of messages and drop the
    // oldest beyond that, so a reconnect can't dump a large backlog of stale
    // telemetry. Small on purpose.
    static constexpr size_t kMaxQueued = 32;
    // The MQTT publish path uses roughly 2.5 KiB of stack; 3 KiB left no
    // margin and the C3 stack guard fired under load.
    static constexpr uint32_t kPublisherStack = 6144;
    static constexpr UBaseType_t kPublisherPrio = 2;

    std::atomic<bool> connected_{false};
    esp_mqtt_client_handle_t client = nullptr;

    std::mutex queueMutex_;
    std::deque<QueuedMessage> messageQueue;
    std::atomic<bool> publisherRunning_{false};
    SemaphoreHandle_t wake_ = nullptr;
    SemaphoreHandle_t stopped_ = nullptr;
    TaskHandle_t publisher_ = nullptr;

    // The event task reads these while the application task may still be
    // registering, so both vectors live under registryMutex_.
    std::mutex registryMutex_;
    std::vector<std::string> subscriptions;
    std::vector<HandlerBinding> bindings;

    // An inbound message, reassembled across MQTT_EVENT_DATA fragments.
    // Touched only from the event-loop task.
    std::string rxTopic_;
    std::string rxPayload_;
    int rxTotal_ = 0;

    static void mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data);
    void handleData(const esp_mqtt_event_t& event);
    void resubscribe();
    void publisherLoop();
    static void publisherTask(void* arg);
    static void dispatchEvent(MqttClient* client, const std::string& topic, const JsonWrapper& data);
};
