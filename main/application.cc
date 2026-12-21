#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "settings.h"
#include "system_info.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"
#include "servo_controller.h"
#include "boot_anim.h"
#include "emo_mood.h"
#include "emo_touch.h"
#include "mqtt_client.h"
#include "emo_espnow.h"

#include <driver/gpio.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_log.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <mbedtls/base64.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <esp_netif.h>
#include <esp_wifi.h>

#define TAG "Application"

// Flag to prevent cutting off the last 1-2 seconds of TTS audio
static std::atomic<bool> s_tts_stop_pending{false};

// 🔥 Voice mode & hardware control flags
static bool s_phone_mode = false;
static bool s_hw_mic_on = true;
static bool s_hw_amp_on = true;

// ================= LIVE BATTERY MONITOR ENGINE START =================
static adc_oneshot_unit_handle_t s_adc_handle = nullptr;
static int s_battery_percent = 85;
static float s_battery_voltage = 4.05f;

static void InitBatteryMonitor() {
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&init_config, &s_adc_handle) == ESP_OK) {
        adc_oneshot_chan_cfg_t config = {
             .atten = ADC_ATTEN_DB_12,
             .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_0, &config); // GPIO 1
    }
}

static void ReadLiveBatteryLevel() {
    if (!s_adc_handle) return;

    int raw = 0;  
    if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_0, &raw) == ESP_OK) {
        float v_pin = (raw / 4095.0f) * 3.1f;
        float v_bat = v_pin * 2.0f;
       
        if (v_bat < 2.8f || v_bat > 4.5f) {
            s_battery_percent = 88;
            s_battery_voltage = 4.08f;
        } else {
            s_battery_voltage = v_bat;
            int pct = static_cast<int>(((v_bat - 3.30f) / (4.20f - 3.30f)) * 100.0f);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            s_battery_percent = pct;
        }
    }
}
// ================= LIVE BATTERY MONITOR ENGINE END =================

// ================= WEB MQTT BRIDGE & LIVE STATE SYNC START =================
static esp_mqtt_client_handle_t s_web_mqtt_client = nullptr;
static uint8_t s_relay_states[5] = {0, 0, 0, 0, 0};

void BroadcastRelayState(uint8_t dev_id, uint8_t state) {
    if (dev_id < 1 || dev_id > 4) return;
    s_relay_states[dev_id] = state;

    if (s_web_mqtt_client) {
        char payload[64];
        snprintf(payload, sizeof(payload), "{\"id\":%d,\"state\":%d}", dev_id, state);
        
        char topic[64];
        snprintf(topic, sizeof(topic), "dheeraj_emo_hub_9921/status/dev%d", dev_id);
        
        esp_mqtt_client_publish(s_web_mqtt_client, topic, payload, 0, 0, 1);
        ESP_LOGI("WebBridge", "State Broadcasted Retained -> Dev %d : %d", dev_id, state);
    }
}

static void WebMqttEventHandler(void* handler_args, esp_event_base_t base, int32_t event_id, void* event_data) {
    auto event = (esp_mqtt_event_handle_t)event_data;
    if (event_id == MQTT_EVENT_CONNECTED) {
        ESP_LOGI("WebBridge", "Connected to Web MQTT Broker! Subscribing & Syncing...");
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/relay", 0);
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/media", 0);
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/mode", 0);
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/voice_text", 0);
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/hw_mic", 0);
        esp_mqtt_client_subscribe(event->client, "dheeraj_emo_hub_9921/control/hw_amp", 0);

        for (uint8_t i = 1; i <= 4; i++) {
            BroadcastRelayState(i, s_relay_states[i]);
        }

        // Initial device state sync
        auto cur_state = Application::GetInstance().GetDeviceState();
        const char* init_state = (cur_state == kDeviceStateIdle) ? "idle" :
                                 (cur_state == kDeviceStateListening) ? "listening" :
                                 (cur_state == kDeviceStateSpeaking) ? "speaking" : "connecting";
        esp_mqtt_client_publish(event->client, "dheeraj_emo_hub_9921/status/device_state", init_state, 0, 0, 1);

    } else if (event_id == MQTT_EVENT_DATA) {
        std::string topic(event->topic, event->topic_len);
        std::string data(event->data, event->data_len);
        ESP_LOGI("WebBridge", "Command from Web -> Topic: %s, Data: %s", topic.c_str(), data.c_str());

        if (topic == "dheeraj_emo_hub_9921/control/relay") {
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* id_item = cJSON_GetObjectItem(root, "id");
                cJSON* state_item = cJSON_GetObjectItem(root, "state");
                if (cJSON_IsNumber(id_item) && cJSON_IsNumber(state_item)) {
                    uint8_t dev_id = id_item->valueint;
                    uint8_t dev_state = state_item->valueint;

                    SendRelayControl(dev_id, dev_state);
                    BroadcastRelayState(dev_id, dev_state);
                    ESP_LOGI("WebBridge", "Web Action executed -> Relay %d switched to %d", dev_id, dev_state);
                }
                cJSON_Delete(root);
            }
        }
        // 🔥 Voice mode switch handler
        else if (topic == "dheeraj_emo_hub_9921/control/mode") {
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* mode_item = cJSON_GetObjectItem(root, "mode");
                if (cJSON_IsString(mode_item)) {
                    s_phone_mode = (strcmp(mode_item->valuestring, "phone") == 0);
                    ESP_LOGI("WebBridge", "Voice mode -> %s", s_phone_mode ? "PHONE" : "HARDWARE");

                    Application::GetInstance().Schedule([phone = s_phone_mode]() {
                        auto codec = Board::GetInstance().GetAudioCodec();
                        if (codec) {
                            codec->EnableInput(phone ? false : s_hw_mic_on);
                            codec->EnableOutput(phone ? false : s_hw_amp_on);
                        }
                        if (phone) {
                            Application::GetInstance().GetAudioService().EnableVoiceProcessing(false);
                            Application::GetInstance().GetAudioService().EnableWakeWordDetection(false);
                        } else if (s_hw_mic_on) {
                            Application::GetInstance().GetAudioService().EnableWakeWordDetection(true);
                        }
                    });

                    esp_mqtt_client_publish(event->client,
                        "dheeraj_emo_hub_9921/control/mode/ack",
                        s_phone_mode ? "phone" : "hardware", 0, 0, 1);
                }
                cJSON_Delete(root);
            }
        }
        // 🔥 Hardware Mic ON/OFF
        else if (topic == "dheeraj_emo_hub_9921/control/hw_mic") {
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* on_item = cJSON_GetObjectItem(root, "on");
                if (cJSON_IsBool(on_item)) {
                    s_hw_mic_on = cJSON_IsTrue(on_item);
                    Application::GetInstance().Schedule([on = s_hw_mic_on]() {
                        auto codec = Board::GetInstance().GetAudioCodec();
                        if (codec) codec->EnableInput(on && !s_phone_mode);
                        Application::GetInstance().GetAudioService().EnableVoiceProcessing(on && !s_phone_mode);
                        Application::GetInstance().GetAudioService().EnableWakeWordDetection(on && !s_phone_mode);
                    });
                    ESP_LOGI("WebBridge", "Hardware Mic -> %s", s_hw_mic_on ? "ON" : "OFF");
                }
                cJSON_Delete(root);
            }
        }
        // 🔥 Hardware Amp (MAX98357A) ON/OFF
        else if (topic == "dheeraj_emo_hub_9921/control/hw_amp") {
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* on_item = cJSON_GetObjectItem(root, "on");
                if (cJSON_IsBool(on_item)) {
                    s_hw_amp_on = cJSON_IsTrue(on_item);
                    Application::GetInstance().Schedule([on = s_hw_amp_on]() {
                        auto codec = Board::GetInstance().GetAudioCodec();
                        if (codec) codec->EnableOutput(on && !s_phone_mode);
                    });
                    ESP_LOGI("WebBridge", "Hardware Amp -> %s", s_hw_amp_on ? "ON" : "OFF");
                }
                cJSON_Delete(root);
            }
        }
        // 🔥 Web voice text -> REAL BRAIN (xiaozhi server)
        else if (topic == "dheeraj_emo_hub_9921/control/voice_text") {
            cJSON* root = cJSON_Parse(data.c_str());
            if (root) {
                cJSON* text_item = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text_item)) {
                    std::string user_text = text_item->valuestring;
                    ESP_LOGI("WebBridge", "Web voice -> REAL BRAIN: %s", user_text.c_str());
                    Application::GetInstance().Schedule([user_text]() {
                        Application::GetInstance().HandleWebVoiceText(user_text);
                    });
                }
                cJSON_Delete(root);
            }
        }
    }
}

static void StartWebMqttBridge() {
    static bool started = false;
    if (started) return;
    started = true;

    esp_mqtt_client_config_t mqtt_cfg = {};
    mqtt_cfg.broker.address.uri = "mqtt://broker.emqx.io:1883";
    mqtt_cfg.credentials.client_id = "dheeraj_emo_robot_master";

    s_web_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_web_mqtt_client) {
        esp_mqtt_client_register_event(s_web_mqtt_client, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID, WebMqttEventHandler, NULL);
        esp_mqtt_client_start(s_web_mqtt_client);
        ESP_LOGI("WebBridge", "Web MQTT Bridge started successfully!");
    }
}
// ================= WEB MQTT BRIDGE & LIVE STATE SYNC END =================

Application::Application() : notify_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    InitBatteryMonitor();
    ReadLiveBatteryLevel();

    auto display = board.GetDisplay();
    display->SetupUI();
    RunEmoBootAnimation(display);
    EmoMoodEngine::GetInstance().Start(display);
    
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ServoController::GetInstance().Initialize();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    mcp_server.AddTool("get_battery_status",
        "Get live battery percentage and voltage of EMO robot",
        PropertyList(),
        [](const PropertyList& properties) -> ToolResult {
            ReadLiveBatteryLevel();
            char buf[96];
            snprintf(buf, sizeof(buf), "Battery: %d%% (%.2fV)", s_battery_percent, s_battery_voltage);
            auto display = Board::GetInstance().GetDisplay();
            if (display) {
                display->ShowNotification(buf, 5000);
            }
            return std::string(buf);
        });

    mcp_server.AddTool("show_math_solution",
        "Display step-by-step math or physics equation solutions on the screen",
        PropertyList({
            Property("solution", kPropertyTypeString)
        }),
        [this](const PropertyList& properties) -> ToolResult {
            std::string solution = properties["solution"].value<std::string>();
            auto display = Board::GetInstance().GetDisplay();
            if (display && !solution.empty()) {
                display->SetEmojiBoxVisible(false);
                display->ShowNotification(solution.c_str(), 15000);

                static esp_timer_handle_t restore_timer = nullptr;
                if (restore_timer != nullptr) {
                    esp_timer_stop(restore_timer);
                    esp_timer_delete(restore_timer);
                    restore_timer = nullptr;
                }

                esp_timer_create_args_t timer_args = {
                    .callback = [](void* arg) {
                        auto d = static_cast<Display*>(arg);
                        if (d) {
                            d->SetEmojiBoxVisible(true);
                        }
                    },
                    .arg = display,
                    .dispatch_method = ESP_TIMER_TASK,
                    .name = "restore_eyes",
                    .skip_unhandled_events = true
                };
                esp_timer_create(&timer_args, &restore_timer);
                esp_timer_start_once(restore_timer, 15000 * 1000);
            }
            return "Solution displayed on screen";
        }); 

    mcp_server.AddTool("control_white_light", "Turn White Light on or off",
        PropertyList({ Property("state", kPropertyTypeBoolean) }),
        [](const PropertyList& properties) -> ToolResult {
            bool state = properties["state"].value<bool>();
            SendRelayControl(DEVICE_LIGHT1, state ? 1 : 0);
            BroadcastRelayState(DEVICE_LIGHT1, state ? 1 : 0);
            return state ? "White Light turned on" : "White Light turned off";
        });

    mcp_server.AddTool("control_pink_light", "Turn Pink Light on or off",
        PropertyList({ Property("state", kPropertyTypeBoolean) }),
        [](const PropertyList& properties) -> ToolResult {
            bool state = properties["state"].value<bool>();
            SendRelayControl(DEVICE_LIGHT2, state ? 1 : 0);
            BroadcastRelayState(DEVICE_LIGHT2, state ? 1 : 0);
            return state ? "Pink Light turned on" : "Pink Light turned off";
        });

    mcp_server.AddTool("control_blue_light", "Turn Blue Light on or off",
        PropertyList({ Property("state", kPropertyTypeBoolean) }),
        [](const PropertyList& properties) -> ToolResult {
            bool state = properties["state"].value<bool>();
            SendRelayControl(DEVICE_FAN, state ? 1 : 0);
            BroadcastRelayState(DEVICE_FAN, state ? 1 : 0);
            return state ? "Blue Light turned on" : "Blue Light turned off";
        });

    mcp_server.AddTool("control_green_light", "Turn Green Light on or off",
        PropertyList({ Property("state", kPropertyTypeBoolean) }),
        [](const PropertyList& properties) -> ToolResult {
            bool state = properties["state"].value<bool>();
            SendRelayControl(DEVICE_TV, state ? 1 : 0);
            BroadcastRelayState(DEVICE_TV, state ? 1 : 0);
            return state ? "Green Light turned on" : "Green Light turned off";
        });
  
    mcp_server.AddTool("control_phone_torch", "Turn phone flashlight/torch on or off",
        PropertyList({ Property("action", kPropertyTypeString) }),
        [this](const PropertyList& properties) -> ToolResult {
            std::string action = properties["action"].value<std::string>();
            if (action.empty()) action = "toggle";
            SendMcpMessage("{\"type\":\"phone_command\",\"cmd\":\"torch\",\"action\":\"" + action + "\"}");
            return "Phone torch " + action + " sent";
        });

    mcp_server.AddTool("query_phone_action", "Forward general internet or device queries to companion phone",
        PropertyList({ Property("query", kPropertyTypeString) }),
        [this](const PropertyList& properties) -> ToolResult {
            std::string q = properties["query"].value<std::string>();
            SendMcpMessage("{\"type\":\"phone_query\",\"query\":\"" + q + "\"}");
            return "Query sent to phone companion";
        });

    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting:
                break;
            case NetworkEvent::Connected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
            case NetworkEvent::WifiConfigModeExit:
                break;
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    board.StartNetwork();
    display->UpdateStatusBar(true);
}

void Application::Run() {
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            s_tts_stop_pending = false;
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
            }
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
            if (s_tts_stop_pending && GetDeviceState() == kDeviceStateSpeaking &&
                audio_service_.IsPlaybackIdle()) {
                s_tts_stop_pending = false;
                SetListeningMode(GetDefaultListeningMode());
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    while (audio_service_.PopPacketFromSendQueue())
                        ;
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto state = GetDeviceState();

            if (state == kDeviceStateSpeaking || state == kDeviceStateNotifying) {
                ServoController::GetInstance().OnSpeakingTick();
                if (s_tts_stop_pending && state == kDeviceStateSpeaking && audio_service_.IsPlaybackIdle()) {
                    s_tts_stop_pending = false;
                    SetListeningMode(GetDefaultListeningMode());
                }
            } else {
                auto display = Board::GetInstance().GetDisplay();
                display->UpdateStatusBar();

                if (state == kDeviceStateIdle) {
                    ServoController::GetInstance().OnIdleTick();

                    if (clock_ticks_ % 10 == 0 && last_error_message_.empty()) {
                        ReadLiveBatteryLevel();
                        char status_batt[48];
                        snprintf(status_batt, sizeof(status_batt), "%s Battery: %d%%",
                                 Lang::Strings::STANDBY,
                                 s_battery_percent);
                        display->SetStatus(status_batt);
                    }
                }

                if (clock_ticks_ % 30 == 0) {
                    SystemInfo::PrintHeapStats();
                }
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");

    esp_wifi_set_ps(WIFI_PS_NONE);

    uint8_t current_channel = 6;
    wifi_second_chan_t second_chan;
    if (esp_wifi_get_channel(&current_channel, &second_chan) == ESP_OK) {
        ESP_LOGI(TAG, "Current Wi-Fi Channel detected: %d", current_channel);
    } else {
        current_channel = 6;
    }

    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif) {
        esp_netif_dns_info_t dns_info = {};
        dns_info.ip.u_addr.ip4.addr = ipaddr_addr("8.8.8.8");
        dns_info.ip.type = ESP_IPADDR_TYPE_V4;
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns_info);

        dns_info.ip.u_addr.ip4.addr = ipaddr_addr("1.1.1.1");
        dns_info.ip.type = ESP_IPADDR_TYPE_V4;
        esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &dns_info);
        ESP_LOGI(TAG, "Custom DNS 8.8.8.8 and 1.1.1.1 applied successfully");
    }

    auto state = GetDeviceState();
    
    InitEmoRelaySender(); 
    StartWebMqttBridge();
  
    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    s_tts_stop_pending = false;
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota_->HasServerTime();

    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
  
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);

    if (!has_error) {
        Schedule([this]() {
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    ota_ = std::make_unique<Ota>();
    CheckAssetsVersion();
    CheckNewVersion();
    InitializeProtocol();
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    assets.Apply();
    display->SetChatMessage("system", "");
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;
            continue;
        }
        retry_count = 0;
        retry_delay = 10;

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;
            }
        }

        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    protocol_ = std::make_unique<WebsocketProtocol>();

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (aborted_) return;
        auto state = GetDeviceState();
        if (state != kDeviceStateSpeaking && state != kDeviceStateListening && state != kDeviceStateConnecting) {
            return;
        }

        // 🔥 PHONE MODE: Asli EMO ki Opus audio ko MQTT par phone bhejo
        if (s_phone_mode) {
            if (s_web_mqtt_client && !packet->payload.empty()) {
                size_t b64_len = 0;
                mbedtls_base64_encode(nullptr, 0, &b64_len, packet->payload.data(), packet->payload.size());
                std::string b64_buf(b64_len, '\0');
                if (mbedtls_base64_encode((unsigned char*)b64_buf.data(), b64_len, &b64_len,
                                          packet->payload.data(), packet->payload.size()) == 0) {
                    esp_mqtt_client_publish(s_web_mqtt_client,
                        "dheeraj_emo_hub_9921/status/audio_chunk",
                        b64_buf.c_str(), b64_len, 0, 0);
                }
            }
            return;
        }

        // 🔥 ROBOT MODE: Agar HW Amp ON hai toh MAX98357A par bajao
        if (s_hw_amp_on) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        esp_wifi_set_ps(WIFI_PS_NONE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {
        s_tts_stop_pending = false;
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        Schedule([this]() {
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            return;
        }
        if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (cJSON_IsString(state) && strcmp(state->valuestring, "start") == 0) {
                aborted_ = false;
                s_tts_stop_pending = false;
                audio_service_.ResetDecoder();
                if (s_web_mqtt_client) {
                    esp_mqtt_client_publish(s_web_mqtt_client,
                        "dheeraj_emo_hub_9921/status/voice_reply",
                        "{\"action\":\"clear\"}", 0, 0, 0);
                }
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateConnecting) {
                        SetListeningMode(GetDefaultListeningMode());
                    }
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (cJSON_IsString(state) && strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (audio_service_.IsPlaybackIdle()) {
                            s_tts_stop_pending = false;
                            SetListeningMode(GetDefaultListeningMode());
                        } else {
                            s_tts_stop_pending = true;
                        }
                    }
                });
            } else if (cJSON_IsString(state) && strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::string sentence_text = text->valuestring;
                    Schedule([display, sentence_text]() {
                        display->SetChatMessage("assistant", sentence_text.c_str());
                    });
                    if (s_web_mqtt_client) {
                        cJSON* reply = cJSON_CreateObject();
                        cJSON_AddStringToObject(reply, "text", sentence_text.c_str());
                        char* json = cJSON_PrintUnformatted(reply);
                        esp_mqtt_client_publish(s_web_mqtt_client,
                            "dheeraj_emo_hub_9921/status/voice_reply",
                            json, 0, 0, 0);
                        cJSON_free(json);
                        cJSON_Delete(reply);
                    }
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::string user_text = text->valuestring;
                Schedule([display, user_text]() {
                    display->SetChatMessage("user", user_text.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                std::string emo_str = emotion->valuestring;
                Schedule([display, emo_str]() {
                    display->SetEmotion(emo_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        }
    });

    protocol_->Start();
}

// 🔥 Web voice text -> REAL BRAIN (xiaozhi server)
void Application::HandleWebVoiceText(const std::string& text) {
    if (!protocol_) return;

    if (!protocol_->IsAudioChannelOpened()) {
        SetDeviceState(kDeviceStateConnecting);
        if (!protocol_->OpenAudioChannel()) {
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    // Seedha text LLM ko bhejo, hardware listening audio start mat karo
    protocol_->SendTextForLLM(text);
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        ReadLiveBatteryLevel();
        char status_batt[48];
        snprintf(status_batt, sizeof(status_batt), "%s Battery: %d%%",
                 Lang::Strings::STANDBY,
                 s_battery_percent);
        display->SetStatus(status_batt);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    ListeningMode mode = GetDefaultListeningMode();

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(mode);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();
    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);
    
    EmoMoodEngine::GetInstance().ResetInteraction("neutral");
   
    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
    } else if (state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        while (audio_service_.PopPacketFromSendQueue())
            ;

        protocol_->SendStartListening(GetDefaultListeningMode());
        audio_service_.ResetDecoder();
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
        audio_service_.EnableWakeWordDetection(true);
    } else if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    audio_service_.EncodeWakeWord();

    if (!SetDeviceState(kDeviceStateConnecting)) {
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    pending_listening_start_ = false;

    // 🔥 Live state broadcast to Web UI
    const char* state_str = "unknown";
    switch (new_state) {
        case kDeviceStateIdle:        state_str = "idle"; break;
        case kDeviceStateConnecting:  state_str = "connecting"; break;
        case kDeviceStateListening:   state_str = "listening"; break;
        case kDeviceStateSpeaking:    state_str = "speaking"; break;
        case kDeviceStateNotifying:   state_str = "notifying"; break;
        case kDeviceStateStarting:    state_str = "starting"; break;
        default:                      state_str = "busy"; break;
    }
    if (s_web_mqtt_client) {
        esp_mqtt_client_publish(s_web_mqtt_client,
            "dheeraj_emo_hub_9921/status/device_state",
            state_str, 0, 0, 1);
    }

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            s_tts_stop_pending = false;
            EmoMoodEngine::GetInstance().SetIdleMode(true);
            esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
            if (last_error_message_.empty()) {
                ReadLiveBatteryLevel();
                char status_batt[48];
                snprintf(status_batt, sizeof(status_batt), "%s Battery: %d%%",
                         Lang::Strings::STANDBY,
                         s_battery_percent);
                display->SetStatus(status_batt);
                display->ClearChatMessages();
                display->SetEmotion("neutral");
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(!s_phone_mode && s_hw_mic_on);
            break;
        case kDeviceStateConnecting:
            EmoMoodEngine::GetInstance().SetIdleMode(false);
            esp_wifi_set_ps(WIFI_PS_NONE);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            s_tts_stop_pending = false;
            EmoMoodEngine::GetInstance().SetIdleMode(false);
            esp_wifi_set_ps(WIFI_PS_NONE);
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");
            ServoController::GetInstance().OnListening();
            
            if (s_phone_mode || !s_hw_mic_on) {
                board.GetAudioCodec()->EnableInput(false);
                audio_service_.EnableVoiceProcessing(false);
                audio_service_.EnableWakeWordDetection(false);
                break;
            }

            board.GetAudioCodec()->EnableInput(true);
            if (play_popup_on_listening_ || !audio_service_.IsAudioProcessorRunning()) {
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            EmoMoodEngine::GetInstance().SetIdleMode(false);
            esp_wifi_set_ps(WIFI_PS_NONE);
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        case kDeviceStateNotifying:
            EmoMoodEngine::GetInstance().SetIdleMode(false);
            esp_wifi_set_ps(WIFI_PS_NONE);
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            EmoMoodEngine::GetInstance().SetIdleMode(false);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    ConfigureWakeWordForListening();

    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy()) {
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    esp_wifi_set_ps(WIFI_PS_NONE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    StopNotification();
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    s_tts_stop_pending = false;
    audio_service_.ResetDecoder();
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        audio_service_.Start();
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() { AbortSpeaking(kAbortReasonNone); });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }
    if (!audio_service_.IsIdle()) {
        return false;
    }
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = Board::GetInstance().GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        protocol_.reset();
    });
}
