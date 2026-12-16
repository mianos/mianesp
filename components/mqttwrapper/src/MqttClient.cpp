#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

#include "esp_log.h"
#include "esp_timer.h"

#include "MqttClient.h"

static const char* TAG = "MqttClient";

namespace {
std::string escapeRegex(const std::string& topic)
{
    static const char* const kSpecial = R"(\^$.|?*+()[]{})";
    std::string out;
    out.reserve(topic.size() + 8);
    for (char c : topic) {
        if (c != '\0' && std::strchr(kSpecial, c) != nullptr) {
            out += '\\';
        }
        out += c;
    }
    return out;
}
} // namespace

MqttClient::MqttClient(esp_mqtt_client_config_t& mqtt_cfg, std::string sensorName)
        : sensorName(std::move(sensorName)) {
    wake_    = xSemaphoreCreateBinary();
    stopped_ = xSemaphoreCreateBinary();
    if (wake_ == nullptr || stopped_ == nullptr) {
        ESP_LOGE(TAG, "out of memory creating the publisher semaphores");
    }
    if (mqtt_cfg.session.last_will.topic == nullptr) {
        statusTopic = "tele/" + this->sensorName + "/LWT";
        mqtt_cfg.session.last_will.topic  = statusTopic.c_str();
        mqtt_cfg.session.last_will.msg    = "Offline";
        mqtt_cfg.session.last_will.qos    = 1;
        mqtt_cfg.session.last_will.retain = 1;
    }
    client = esp_mqtt_client_init(&mqtt_cfg);
    if (client == nullptr) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return;
    }
    const esp_err_t err = esp_mqtt_client_register_event(
        client, static_cast<esp_mqtt_event_id_t>(ESP_EVENT_ANY_ID), mqtt_event_handler, this);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "registering the event handler failed: %s", esp_err_to_name(err));
    }
}

MqttClient::~MqttClient() {
    publisherRunning_.store(false);
    if (wake_ != nullptr) {
        xSemaphoreGive(wake_);
    }
    if (publisher_ != nullptr) {
        if (stopped_ == nullptr || xSemaphoreTake(stopped_, pdMS_TO_TICKS(2000)) != pdTRUE) {
            ESP_LOGE(TAG, "the publisher task did not stop; leaking the client");
            return;
        }
    }
    if (client != nullptr) {
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
        client = nullptr;
    }
    if (wake_ != nullptr) {
        vSemaphoreDelete(wake_);
        wake_ = nullptr;
    }
    if (stopped_ != nullptr) {
        vSemaphoreDelete(stopped_);
        stopped_ = nullptr;
    }
}

void MqttClient::start() {
    if (client == nullptr) {
        return;
    }
    if (publisher_ == nullptr && wake_ != nullptr && stopped_ != nullptr) {
        publisherRunning_.store(true);
        if (xTaskCreate(publisherTask, "mqtt_pub", kPublisherStack, this, kPublisherPrio,
                        &publisher_) != pdPASS) {
            ESP_LOGE(TAG, "creating the publisher task failed");
            publisherRunning_.store(false);
            publisher_ = nullptr;
        }
    }
    const esp_err_t err = esp_mqtt_client_start(client);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
    }
}

void MqttClient::publish(std::string topic, std::string data, int qos) {
    if (client == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (messageQueue.size() >= kMaxQueued) {
            messageQueue.pop_front();  // drop oldest; telemetry favours fresh data
        }
        messageQueue.push_back({std::move(topic), std::move(data), qos});
    }
    if (wake_ != nullptr) {
        xSemaphoreGive(wake_);
    }
}

void MqttClient::publisherTask(void* arg) {
    static_cast<MqttClient*>(arg)->publisherLoop();
}

void MqttClient::publisherLoop() {
    while (publisherRunning_.load()) {
        if (wake_ != nullptr) {
            xSemaphoreTake(wake_, pdMS_TO_TICKS(1000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        if (!publisherRunning_.load()) {
            break;
        }
        if (!connected_.load()) {
            continue;
        }
        std::deque<QueuedMessage> batch;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            batch.swap(messageQueue);
        }
        for (const auto& msg : batch) {
            // enqueue() only copies into the esp-mqtt outbox; the MQTT task
            // does the socket write, so a stalled broker cannot block a caller.
            // The outbox is also still usable once the connection has dropped,
            // which is why the rest of the batch is not put back on failure.
            const int r = esp_mqtt_client_enqueue(client, msg.topic.c_str(), msg.data.c_str(), 0,
                                                  msg.qos, 0, true);
            if (r < 0) {
                ESP_LOGW(TAG, "publish %s: outbox refused the message", msg.topic.c_str());
            }
        }
    }
    publisher_ = nullptr;
    if (stopped_ != nullptr) {
        xSemaphoreGive(stopped_);
    }
    vTaskDelete(nullptr);
}

void MqttClient::subscribe(std::string topic) {
    {
        std::lock_guard<std::mutex> lock(registryMutex_);
        if (std::find(subscriptions.begin(), subscriptions.end(), topic) != subscriptions.end()) {
            return;
        }
        subscriptions.push_back(topic);
    }
    // Perform subscription immediately only if already connected; otherwise it
    // happens in resubscribe() on the next connect.
    if (connected_.load() && client != nullptr) {
        esp_mqtt_client_subscribe(client, topic.c_str(), 0);
    }
}

void MqttClient::resubscribe() {
    std::vector<std::string> topics;
    {
        std::lock_guard<std::mutex> lock(registryMutex_);
        topics = subscriptions;
    }
    for (const auto& topic : topics) {
        esp_mqtt_client_subscribe(client, topic.c_str(), 0);
    }
}

void MqttClient::registerHandler(const std::string topic,
                                 const std::regex pattern,
                                 HandlerFunc handler, void* context) {
    {
        std::lock_guard<std::mutex> lock(registryMutex_);
        bindings.push_back({topic, pattern, std::move(handler), context});
    }
    subscribe(topic);
}

void MqttClient::registerExactHandler(const std::string topic, HandlerFunc handler, void* context) {
    registerHandler(topic, std::regex(escapeRegex(topic)), std::move(handler), context);
}

void MqttClient::dispatchEvent(MqttClient* client, const std::string& topic, const JsonWrapper& data) {
    std::vector<HandlerBinding> snapshot;
    {
        std::lock_guard<std::mutex> lock(client->registryMutex_);
        snapshot = client->bindings;
    }
    for (const auto& binding : snapshot) {
        if (!std::regex_match(topic, binding.matchPattern)) {
            continue;
        }
        if (!binding.handler) {
            continue;
        }
        const esp_err_t err = binding.handler(client, topic, data, binding.context);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "handler for %s returned %s", topic.c_str(), esp_err_to_name(err));
        }
        return;  // Assuming only one handler per topic pattern
    }
    ESP_LOGW(TAG, "Unhandled topic: %s", topic.c_str());
}

void MqttClient::handleData(const esp_mqtt_event_t& event) {
    const int offset = event.current_data_offset;
    if (offset == 0) {
        rxTopic_.assign(event.topic != nullptr ? event.topic : "",
                        event.topic != nullptr ? event.topic_len : 0);
        rxPayload_.clear();
        rxTotal_ = event.total_data_len;
    } else if (event.total_data_len != rxTotal_ ||
               static_cast<int>(rxPayload_.size()) != offset) {
        ESP_LOGW(TAG, "fragment on %s out of order (offset %d, have %u of %d)",
                 rxTopic_.c_str(), offset, static_cast<unsigned>(rxPayload_.size()), rxTotal_);
        rxTopic_.clear();
        rxPayload_.clear();
        rxTotal_ = 0;
        return;
    }
    if (event.data != nullptr && event.data_len > 0) {
        rxPayload_.append(event.data, event.data_len);
    }
    if (offset + event.data_len < rxTotal_) {
        return;
    }

    std::string topic   = std::move(rxTopic_);
    std::string payload = std::move(rxPayload_);
    rxTopic_.clear();
    rxPayload_.clear();
    rxTotal_ = 0;

    auto jsonPayload = JsonWrapper::Parse(payload);
    if (jsonPayload.Empty()) {
        ESP_LOGW(TAG, "message on %s is not a JSON object", topic.c_str());
        return;
    }
    dispatchEvent(this, topic, jsonPayload);
}

void MqttClient::mqtt_event_handler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
    auto* self  = static_cast<MqttClient*>(handler_args);
    auto* event = static_cast<esp_mqtt_event_handle_t>(event_data);
    if (self == nullptr || event == nullptr) {
        return;
    }

    switch (event->event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
        self->connected_.store(true);
        if (!self->statusTopic.empty()) {
            esp_mqtt_client_enqueue(self->client, self->statusTopic.c_str(), "Online", 0, 1, 1, true);
        }
        self->resubscribe();
        if (self->wake_ != nullptr) {
            xSemaphoreGive(self->wake_);
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
        self->connected_.store(false);
        self->rxTopic_.clear();
        self->rxPayload_.clear();
        self->rxTotal_ = 0;
        break;
    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
        break;
    case MQTT_EVENT_UNSUBSCRIBED:
        break;
    case MQTT_EVENT_PUBLISHED:
        break;
    case MQTT_EVENT_DATA:
        self->handleData(*event);
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGW(TAG, "MQTT_EVENT_ERROR");
        if (event->error_handle != nullptr) {
            ESP_LOGW(TAG,
                     "  type=%d connect_return_code=%d errno=%d tls_err=%d stack_err=%d cert_flags=%d",
                     static_cast<int>(event->error_handle->error_type),
                     static_cast<int>(event->error_handle->connect_return_code),
                     event->error_handle->esp_transport_sock_errno,
                     static_cast<int>(event->error_handle->esp_tls_last_esp_err),
                     event->error_handle->esp_tls_stack_err,
                     event->error_handle->esp_tls_cert_verify_flags);
        }
        break;
    default:
        ESP_LOGI(TAG, "Other MQTT Event ID: %d", event->event_id);
        break;
    }
}

bool MqttClient::wait_for_connection(uint32_t timeoutMs) {
    if (client == nullptr) {
        return false;
    }
    const int64_t startUs = esp_timer_get_time();
    while (!connected_.load()) {
        if (timeoutMs != portMAX_DELAY &&
            esp_timer_get_time() - startUs >= static_cast<int64_t>(timeoutMs) * 1000) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    ESP_LOGI(TAG, "Connected");
    return true;
}
