#include "weather_manager.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "cJSON.h"
#include "zlib.h"
#include "wifi_manager.h"
#include "settings.h"
#include <string.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <utility>
#include <memory>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char *TAG = "WeatherManager";

static constexpr uint32_t kWeatherRetryIntervalMs = 5UL * 60UL * 1000UL;
static constexpr uint32_t kWeatherWifiRetryIntervalMs = 60UL * 1000UL;
static std::atomic<TaskHandle_t> s_weather_refresh_task{nullptr};

// HTTP 响应缓冲区（分配在 SPIRAM 上，避免占用宝贵的内部 RAM）
static char* response_buffer = NULL;
static int response_len = 0;
static const int RESPONSE_BUFFER_SIZE = 24576;

// GZIP 解压缓冲区（和风天气 API 默认返回 gzip 压缩数据）
static char* decompressed_buffer = NULL;
static const int DECOMPRESSED_BUFFER_SIZE = 24576;

esp_err_t WeatherManager::http_event_handler(esp_http_client_event_t *evt) {
    switch(evt->event_id) {
        case HTTP_EVENT_ON_DATA:
            if (response_buffer && response_len + evt->data_len < RESPONSE_BUFFER_SIZE - 1) {
                memcpy(response_buffer + response_len, evt->data, evt->data_len);
                response_len += evt->data_len;
            }
            break;
        default:
            break;
    }
    return ESP_OK;
}

WeatherManager::WeatherManager() {
    response_buffer = (char*)heap_caps_malloc(RESPONSE_BUFFER_SIZE, MALLOC_CAP_SPIRAM);
    decompressed_buffer = (char*)heap_caps_malloc(DECOMPRESSED_BUFFER_SIZE, MALLOC_CAP_SPIRAM);
    Settings settings("weather", false);
    fixed_city_ = settings.GetString("city", "");
    if (!fixed_city_.empty()) {
        ESP_LOGI(TAG, "已加载固定天气城市: %s", fixed_city_.c_str());
    }
}

WeatherManager& WeatherManager::getInstance() {
    static WeatherManager instance;
    return instance;
}

void WeatherManager::setApiConfig(const char* key, const char* host) {
    std::lock_guard<std::mutex> lock(mutex_);
    api_key_ = key ? key : "";
    api_host_ = host ? host : "";
}

bool WeatherManager::updateFromExternal(const std::string& city,
                                        const std::string& weather_text,
                                        const std::string& temperature,
                                        const std::string& update_time,
                                        const std::string& icon,
                                        const std::string& humidity) {
    if (city.empty() || weather_text.empty() || temperature.empty()) {
        ESP_LOGW(TAG, "外部天气数据无效：city/text/temp 不能为空");
        return false;
    }

    setFixedCity(city, false);
    std::string resolved_city;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        resolved_city = fixed_city_.empty() ? city : fixed_city_;
        latest_data_.city = resolved_city;
        latest_data_.text = weather_text;
        latest_data_.temp = temperature;
        latest_data_.icon = icon;
        latest_data_.humidity = humidity;
        latest_data_.update_time = update_time.empty() ? "mcp" : update_time;
        latest_data_.valid = true;
        data_version_.fetch_add(1);
    }

    ESP_LOGI(TAG, "天气已由外部写入: %s %s %s°C",
             resolved_city.c_str(),
             weather_text.c_str(),
             temperature.c_str());
    return true;
}

namespace {

std::string WeatherJsonString(cJSON *object, const char *key) {
    cJSON *item = cJSON_GetObjectItem(object, key);
    if (!item) return "";
    if (cJSON_IsString(item) && item->valuestring) return item->valuestring;
    if (cJSON_IsNumber(item)) {
        char buf[32];
        if (item->valuedouble == static_cast<double>(item->valueint)) {
            snprintf(buf, sizeof(buf), "%d", item->valueint);
        } else {
            snprintf(buf, sizeof(buf), "%g", item->valuedouble);
        }
        return buf;
    }
    return "";
}

std::string WeatherJsonFirst(cJSON *object, const char *first, const char *second) {
    std::string value = WeatherJsonString(object, first);
    if (value.empty() && second) value = WeatherJsonString(object, second);
    return value;
}

std::string WeatherBoardDateText(int day_offset) {
    time_t now = time(nullptr);
    struct tm local = {};
    localtime_r(&now, &local);
    local.tm_mday += day_offset;
    local.tm_hour = 12;
    local.tm_min = 0;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    time_t target = mktime(&local);
    if (target <= 0) return "";
    localtime_r(&target, &local);
    char buf[16];
    strftime(buf, sizeof(buf), "%Y-%m-%d", &local);
    return buf;
}

}  // namespace

bool WeatherManager::updateBoardFromJson(const std::string& json_text) {
    cJSON *root = cJSON_Parse(json_text.c_str());
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ESP_LOGW(TAG, "天气看板 JSON 解析失败");
        return false;
    }

    std::unique_ptr<WeatherBoardData> next_holder(new WeatherBoardData());
    WeatherBoardData &next = *next_holder;
    next.icon = WeatherJsonString(root, "icon");
    next.humidity = WeatherJsonString(root, "humidity");
    next.temp_min = WeatherJsonFirst(root, "temp_min", "min");
    next.temp_max = WeatherJsonFirst(root, "temp_max", "max");
    next.aqi = WeatherJsonString(root, "aqi");
    next.aqi_category = WeatherJsonFirst(root, "aqi_category", "category");
    next.wind_dir = WeatherJsonString(root, "wind_dir");
    next.wind_scale = WeatherJsonString(root, "wind_scale");
    next.sunrise = WeatherJsonString(root, "sunrise");
    next.sunset = WeatherJsonString(root, "sunset");
    next.advice = WeatherJsonString(root, "advice");

    cJSON *alerts = cJSON_GetObjectItem(root, "alerts");
    if (alerts && cJSON_IsArray(alerts)) {
        const int count = cJSON_GetArraySize(alerts);
        for (int i = 0; i < count && next.alert_count < 3; ++i) {
            cJSON *item = cJSON_GetArrayItem(alerts, i);
            if (item && cJSON_IsString(item) && item->valuestring &&
                item->valuestring[0] != '\0') {
                next.alerts[next.alert_count++] = item->valuestring;
            }
        }
    } else if (alerts && cJSON_IsString(alerts) && alerts->valuestring &&
               alerts->valuestring[0] != '\0') {
        next.alerts[0] = alerts->valuestring;
        next.alert_count = 1;
    }

    cJSON *forecast = cJSON_GetObjectItem(root, "forecast");
    if (forecast && cJSON_IsArray(forecast)) {
        const int count = cJSON_GetArraySize(forecast);
        for (int i = 0; i < count && next.forecast_count < kWeatherForecastDays; ++i) {
            cJSON *item = cJSON_GetArrayItem(forecast, i);
            if (!cJSON_IsObject(item)) continue;
            WeatherForecastDay day;
            day.date = WeatherJsonString(item, "date");
            if (day.date.empty()) day.date = WeatherBoardDateText(next.forecast_count);
            day.text = WeatherJsonString(item, "text");
            day.icon = WeatherJsonString(item, "icon");
            day.temp_min = WeatherJsonFirst(item, "temp_min", "min");
            if (day.temp_min.empty()) day.temp_min = WeatherJsonFirst(item, "low", nullptr);
            day.temp_max = WeatherJsonFirst(item, "temp_max", "max");
            if (day.temp_max.empty()) day.temp_max = WeatherJsonFirst(item, "high", nullptr);
            day.humidity = WeatherJsonString(item, "humidity");
            day.wind_dir = WeatherJsonString(item, "wind_dir");
            day.wind_scale = WeatherJsonString(item, "wind_scale");
            day.sunrise = WeatherJsonString(item, "sunrise");
            day.sunset = WeatherJsonString(item, "sunset");
            day.valid = !day.date.empty() || !day.text.empty() ||
                        !day.temp_min.empty() || !day.temp_max.empty();
            if (day.valid) next.forecast[next.forecast_count++] = day;
        }
    }

    if (next.forecast_count > 0) {
        WeatherForecastDay &today = next.forecast[0];
        if (today.humidity.empty()) today.humidity = next.humidity;
        if (today.wind_dir.empty()) today.wind_dir = next.wind_dir;
        if (today.wind_scale.empty()) today.wind_scale = next.wind_scale;
        if (today.sunrise.empty()) today.sunrise = next.sunrise;
        if (today.sunset.empty()) today.sunset = next.sunset;
    }

    next.valid = true;
    const int log_forecast_count = next.forecast_count;
    const int log_alert_count = next.alert_count;
    const std::string log_aqi = next.aqi;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        board_data_ = std::move(next);
        data_version_.fetch_add(1);
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "天气看板数据已更新: 预报%d天, 预警%d条, AQI=%s",
             log_forecast_count, log_alert_count,
             log_aqi.empty() ? "--" : log_aqi.c_str());
    return true;
}

// GZIP 安全解压（和风天气 API 返回 gzip 格式）
static bool decompress_gzip_safe(const uint8_t* src, int src_len, char* dst, int dst_max_len, int* out_len) {
    if (src_len < 18 || src[0] != 0x1f || src[1] != 0x8b) return false;
    z_stream strm = {};
    strm.next_in = (Bytef*)src;
    strm.avail_in = src_len;
    strm.next_out = (Bytef*)dst;
    strm.avail_out = dst_max_len - 1;
    if (inflateInit2(&strm, 15 + 16) != Z_OK) return false;
    int ret = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (ret != Z_STREAM_END && ret != Z_OK) return false;
    *out_len = dst_max_len - 1 - strm.avail_out;
    dst[*out_len] = '\0';
    return true;
}

// 判断城市名是否可用于 UI 展示（排除 "Ip" 这类占位值）
static bool is_valid_display_city(const char* city) {
    if (city == nullptr || city[0] == '\0') {
        return false;
    }
    std::string normalized(city);
    normalized.erase(std::remove_if(normalized.begin(), normalized.end(), ::isspace), normalized.end());
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return normalized != "ip" && normalized != "auto_ip" && normalized != "unknown";
}

// 优先使用更像“真实地名”的字段，避免把 "Ip" 显示到页面上
static std::string pick_city_name_for_display(cJSON* first_city, const std::string& fallback_city) {
    const char* keys[] = {"adm2", "adm1", "name"};
    for (const char* key : keys) {
        cJSON* item = cJSON_GetObjectItem(first_city, key);
        if (item && cJSON_IsString(item) && is_valid_display_city(item->valuestring)) {
            return item->valuestring;
        }
    }
    return fallback_city;
}

namespace {

std::string TruncateUtf8(const std::string &text, size_t max_chars) {
    size_t offset = 0;
    size_t chars = 0;
    while (offset < text.size() && chars < max_chars) {
        const unsigned char c = static_cast<unsigned char>(text[offset]);
        size_t len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (offset + len > text.size()) break;
        offset += len;
        ++chars;
    }
    return text.substr(0, offset);
}

std::string AlertShortColor(std::string code) {
    for (char &ch : code) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (code == "blue") return "蓝";
    if (code == "yellow") return "黄";
    if (code == "orange") return "橙";
    if (code == "red") return "红";
    if (code == "white") return "白";
    if (code == "black") return "黑";
    return "";
}

std::string WeatherAlertTitle(cJSON *item) {
    std::string event;
    cJSON *event_type = cJSON_GetObjectItem(item, "eventType");
    if (cJSON_IsObject(event_type)) {
        event = WeatherJsonString(event_type, "name");
    } else if (cJSON_IsString(event_type) && event_type->valuestring) {
        event = event_type->valuestring;
    }
    if (event.empty()) event = WeatherJsonString(item, "typeName");

    std::string color_code;
    cJSON *color = cJSON_GetObjectItem(item, "color");
    if (cJSON_IsObject(color)) {
        color_code = WeatherJsonString(color, "code");
    } else if (cJSON_IsString(color) && color->valuestring) {
        color_code = color->valuestring;
    }
    if (color_code.empty()) color_code = WeatherJsonString(item, "severityColor");

    std::string title;
    if (!event.empty()) {
        title = event + AlertShortColor(color_code);
    } else {
        title = WeatherJsonString(item, "headline");
        if (title.empty()) title = WeatherJsonString(item, "title");
    }
    return TruncateUtf8(title, 6);
}

std::string UrlEncode(const std::string &value) {
    static const char *hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 3);
    for (unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out.push_back(static_cast<char>(ch));
        } else {
            out.push_back('%');
            out.push_back(hex[ch >> 4]);
            out.push_back(hex[ch & 0x0F]);
        }
    }
    return out;
}

}  // namespace

const char* WeatherManager::httpGetJson(const char* stage, const char* url, int timeout_ms,
                                        const std::string& api_key, const std::string& api_host) {
    if (!response_buffer || !decompressed_buffer || !url || api_key.empty()) {
        return nullptr;
    }

    response_len = 0;
    memset(response_buffer, 0, RESPONSE_BUFFER_SIZE);

    esp_http_client_config_t config = {};
    config.url = url;
    config.event_handler = http_event_handler;
    config.timeout_ms = timeout_ms;
    config.crt_bundle_attach = esp_crt_bundle_attach;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "和风%s请求初始化失败", stage ? stage : "unknown");
        return nullptr;
    }
    esp_http_client_set_header(client, "Host", api_host.c_str());
    esp_http_client_set_header(client, "X-QW-Api-Key", api_key.c_str());
    esp_http_client_set_header(client, "User-Agent", "ESP32-Weather-Station");
    esp_http_client_set_header(client, "Accept-Encoding", "gzip");

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    if (err != ESP_OK || status_code != 200 || response_len <= 0) {
        ESP_LOGW(TAG, "和风%s请求失败 (err=%d, status=%d, len=%d)",
                 stage ? stage : "unknown", err, status_code, response_len);
        esp_http_client_cleanup(client);
        return nullptr;
    }

    int decompressed_len = 0;
    const char *result = nullptr;
    if (decompress_gzip_safe(reinterpret_cast<const uint8_t*>(response_buffer),
                             response_len,
                             decompressed_buffer,
                             DECOMPRESSED_BUFFER_SIZE,
                             &decompressed_len)) {
        result = decompressed_buffer;
    } else {
        response_buffer[response_len] = '\0';
        result = response_buffer;
    }
    esp_http_client_cleanup(client);
    return result;
}

void WeatherManager::startAutoRefresh(uint32_t interval_ms) {
    if (interval_ms == 0) interval_ms = 30UL * 60UL * 1000UL;
    refresh_interval_ms_.store(interval_ms);

    std::lock_guard<std::mutex> lock(mutex_);
    if (s_weather_refresh_task.load() != nullptr) return;
    if (api_key_.empty() || api_host_.empty()) {
        ESP_LOGW(TAG, "和风天气 API 未配置，跳过自动刷新任务");
        return;
    }

    TaskHandle_t handle = nullptr;
    BaseType_t rc = xTaskCreate(AutoRefreshTask, "weather_refresh", 8192, this, 1,
                                &handle);
    if (rc == pdPASS) {
        s_weather_refresh_task.store(handle);
        ESP_LOGI(TAG, "和风天气自动刷新已启动，间隔 %lu 分钟",
                 static_cast<unsigned long>(interval_ms / 60000UL));
    } else {
        ESP_LOGE(TAG, "和风天气自动刷新任务创建失败");
    }
}

void WeatherManager::requestRefresh() {
    TaskHandle_t handle = s_weather_refresh_task.load();
    if (handle) {
        xTaskNotifyGive(handle);
    }
}

void WeatherManager::AutoRefreshTask(void *arg) {
    WeatherManager *self = static_cast<WeatherManager*>(arg);
    bool initial_wait = true;

    for (;;) {
        if (initial_wait) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(15000));
            initial_wait = false;
        }
        uint32_t delay_ms = kWeatherWifiRetryIntervalMs;
        if (WifiManager::GetInstance().IsConnected()) {
            ESP_LOGI(TAG, "自动更新天气开始");
            bool ok = self->update();
            if (ok) {
                delay_ms = self->refresh_interval_ms_.load();
                ESP_LOGI(TAG, "自动更新天气完成，%lu 分钟后再次更新",
                         static_cast<unsigned long>(delay_ms / 60000UL));
            } else {
                delay_ms = kWeatherRetryIntervalMs;
                ESP_LOGW(TAG, "自动更新天气失败，%lu 分钟后重试",
                         static_cast<unsigned long>(delay_ms / 60000UL));
            }
        } else {
            ESP_LOGD(TAG, "WiFi 未连接，暂不更新天气");
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delay_ms));
    }
}

bool WeatherManager::update() {
    // 串行化共享 SPIRAM HTTP 缓冲区访问，同时绝不在持 mutex_ 期间阻塞网络 IO
    std::lock_guard<std::mutex> http_lock(http_mutex_);

    std::string api_key;
    std::string api_host;
    std::string fixed_city_snapshot;
    uint32_t epoch_snapshot = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        api_key = api_key_;
        api_host = api_host_;
        fixed_city_snapshot = fixed_city_;
        epoch_snapshot = city_epoch_.load();
    }

    if (!response_buffer || !decompressed_buffer || api_key.empty() || api_host.empty()) {
        ESP_LOGW(TAG, "和风天气 API 未配置或缓冲区未分配");
        return false;
    }

    const bool fixed_city = !fixed_city_snapshot.empty();
    double lat = 31.23, lon = 120.62;
    std::string city_name = fixed_city ? fixed_city_snapshot : "苏州";
    bool geo_ok = false;

    char geo_url[768];
    if (fixed_city) {
        const std::string encoded_city = UrlEncode(fixed_city_snapshot);
        snprintf(geo_url, sizeof(geo_url),
                 "https://%s/geo/v2/city/lookup?location=%s&number=1&lang=zh",
                 api_host.c_str(), encoded_city.c_str());
        ESP_LOGI(TAG, "按固定城市定位: %s", fixed_city_snapshot.c_str());
    } else {
        snprintf(geo_url, sizeof(geo_url),
                 "https://%s/geo/v2/city/lookup?location=auto_ip&lang=zh",
                 api_host.c_str());
    }
    const char *geo_json = httpGetJson("geo", geo_url, 8000, api_key, api_host);
    if (geo_json) {
        cJSON *root = cJSON_Parse(geo_json);
        if (root) {
            cJSON *code = cJSON_GetObjectItem(root, "code");
            if (cJSON_IsString(code) && code->valuestring &&
                strcmp(code->valuestring, "200") == 0) {
                cJSON *locations = cJSON_GetObjectItem(root, "location");
                if (cJSON_IsArray(locations) && cJSON_GetArraySize(locations) > 0) {
                    cJSON *first = cJSON_GetArrayItem(locations, 0);
                    cJSON *lat_item = cJSON_GetObjectItem(first, "lat");
                    cJSON *lon_item = cJSON_GetObjectItem(first, "lon");
                    if (cJSON_IsString(lat_item) && cJSON_IsString(lon_item)) {
                        lat = atof(lat_item->valuestring);
                        lon = atof(lon_item->valuestring);
                        geo_ok = true;
                        if (!fixed_city) {
                            city_name = pick_city_name_for_display(first, city_name);
                        }
                        ESP_LOGI(TAG, "%s定位成功: %s (%.2f, %.2f)",
                                 fixed_city ? "固定城市" : "和风IP",
                                 city_name.c_str(), lat, lon);
                    }
                }
            } else {
                const char *api_code = (cJSON_IsString(code) && code->valuestring)
                                           ? code->valuestring : "null";
                if (fixed_city) {
                    ESP_LOGW(TAG, "固定城市定位返回 code=%s", api_code);
                } else {
                    ESP_LOGW(TAG, "和风定位返回 code=%s，使用默认城市", api_code);
                }
            }
            cJSON_Delete(root);
        } else {
            if (fixed_city) {
                ESP_LOGW(TAG, "固定城市定位 JSON 解析失败");
            } else {
                ESP_LOGW(TAG, "和风定位 JSON 解析失败，使用默认城市");
            }
        }
    } else {
        if (fixed_city) {
            ESP_LOGW(TAG, "固定城市定位请求失败");
        } else {
            ESP_LOGW(TAG, "和风定位失败，使用默认城市");
        }
    }
    if (fixed_city && !geo_ok) {
        ESP_LOGE(TAG, "固定城市 %s 无法定位，本次不更新天气，避免回退到 IP 城市",
                 fixed_city_snapshot.c_str());
        return false;
    }

    bool now_ok = false;
    WeatherData parsed_now;
    char now_url[512];
    snprintf(now_url, sizeof(now_url),
             "https://%s/v7/weather/now?location=%.2f,%.2f&lang=zh&unit=m",
             api_host.c_str(), lon, lat);
    const char *now_json = httpGetJson("now", now_url, 15000, api_key, api_host);
    if (now_json && parseWeatherJson(now_json, parsed_now)) {
        parsed_now.city = city_name;
        parsed_now.update_time = "qweather";
        now_ok = true;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (city_epoch_.load() != epoch_snapshot) {
                ESP_LOGI(TAG, "城市配置在刷新期间已变更，放弃本次旧城市天气提交");
                return false;
            }
            latest_data_ = parsed_now;
            data_version_.fetch_add(1);
        }
    }

    // 仅收集本次网络请求实际拉取到的子字段，提交时增量合并到实时 board_data_，
    // 避免覆盖并发期间 MCP updateBoardFromJson() 写入的新数据。
    bool has_daily = false;
    std::unique_ptr<WeatherForecastDay[]> parsed_daily(
        new WeatherForecastDay[kWeatherForecastDays]);
    int parsed_daily_count = 0;

    char daily_url[512];
    snprintf(daily_url, sizeof(daily_url),
             "https://%s/v7/weather/7d?location=%.2f,%.2f&lang=zh&unit=m",
             api_host.c_str(), lon, lat);
    const char *daily_json = httpGetJson("daily", daily_url, 15000, api_key, api_host);
    if (daily_json) {
        cJSON *root = cJSON_Parse(daily_json);
        if (root) {
            cJSON *code = cJSON_GetObjectItem(root, "code");
            if (cJSON_IsString(code) && code->valuestring &&
                strcmp(code->valuestring, "200") == 0) {
                cJSON *daily = cJSON_GetObjectItem(root, "daily");
                if (cJSON_IsArray(daily)) {
                    int count = cJSON_GetArraySize(daily);
                    if (count > kWeatherForecastDays) count = kWeatherForecastDays;
                    for (int i = 0; i < count; ++i) {
                        cJSON *item = cJSON_GetArrayItem(daily, i);
                        if (!cJSON_IsObject(item)) continue;
                        WeatherForecastDay &day = parsed_daily[parsed_daily_count];
                        day.date = WeatherJsonString(item, "fxDate");
                        day.text = WeatherJsonString(item, "textDay");
                        day.icon = WeatherJsonString(item, "iconDay");
                        day.temp_max = WeatherJsonString(item, "tempMax");
                        day.temp_min = WeatherJsonString(item, "tempMin");
                        day.humidity = WeatherJsonString(item, "humidity");
                        day.wind_dir = WeatherJsonString(item, "windDirDay");
                        day.wind_scale = WeatherJsonString(item, "windScaleDay");
                        day.sunrise = WeatherJsonString(item, "sunrise");
                        day.sunset = WeatherJsonString(item, "sunset");
                        day.valid = !day.date.empty() &&
                                    (!day.text.empty() || !day.temp_max.empty() ||
                                     !day.temp_min.empty());
                        if (day.valid) ++parsed_daily_count;
                    }
                    if (parsed_daily_count > 0) {
                        has_daily = true;
                        ESP_LOGI(TAG, "和风 7 日预报解析成功: %d 天", parsed_daily_count);
                    }
                }
            } else {
                const char *api_code = (cJSON_IsString(code) && code->valuestring)
                                           ? code->valuestring : "null";
                ESP_LOGW(TAG, "和风预报返回 code=%s", api_code);
            }
            cJSON_Delete(root);
        } else {
            ESP_LOGW(TAG, "和风预报 JSON 解析失败");
        }
    }

    bool has_air = false;
    std::string fetched_aqi;
    std::string fetched_aqi_category;
    char air_url[320];
    snprintf(air_url, sizeof(air_url),
             "https://%s/airquality/v1/current/%.2f/%.2f?lang=zh",
             api_host.c_str(), lat, lon);
    const char *air_json = httpGetJson("air", air_url, 15000, api_key, api_host);
    if (air_json) {
        cJSON *root = cJSON_Parse(air_json);
        if (root) {
            cJSON *indexes = cJSON_GetObjectItem(root, "indexes");
            cJSON *index = (cJSON_IsArray(indexes) && cJSON_GetArraySize(indexes) > 0)
                               ? cJSON_GetArrayItem(indexes, 0) : nullptr;
            if (cJSON_IsObject(index)) {
                std::string aqi = WeatherJsonFirst(index, "aqiDisplay", "aqi");
                std::string category = WeatherJsonString(index, "category");
                if (!aqi.empty() && !category.empty()) {
                    fetched_aqi = std::move(aqi);
                    fetched_aqi_category = std::move(category);
                    has_air = true;
                    ESP_LOGI(TAG, "和风 AQI: %s %s", fetched_aqi.c_str(), fetched_aqi_category.c_str());
                }
            } else {
                ESP_LOGW(TAG, "和风空气质量响应缺少 indexes");
            }
            cJSON_Delete(root);
        } else {
            ESP_LOGW(TAG, "和风空气质量 JSON 解析失败");
        }
    }

    bool has_alerts = false;
    std::string fetched_alerts[3];
    int fetched_alert_count = 0;
    char alert_url[320];
    snprintf(alert_url, sizeof(alert_url),
             "https://%s/weatheralert/v1/current/%.2f/%.2f?lang=zh&localTime=true",
             api_host.c_str(), lat, lon);
    const char *alert_json = httpGetJson("alert", alert_url, 15000, api_key, api_host);
    if (alert_json) {
        cJSON *root = cJSON_Parse(alert_json);
        if (root) {
            cJSON *alerts = cJSON_GetObjectItem(root, "alerts");
            if (cJSON_IsArray(alerts)) {
                const int count = cJSON_GetArraySize(alerts);
                for (int i = 0; i < count && fetched_alert_count < 3; ++i) {
                    cJSON *item = cJSON_GetArrayItem(alerts, i);
                    if (!cJSON_IsObject(item)) continue;
                    std::string title = WeatherAlertTitle(item);
                    if (!title.empty()) fetched_alerts[fetched_alert_count++] = std::move(title);
                }
                has_alerts = true;
                ESP_LOGI(TAG, "和风预警解析成功: %d 条", fetched_alert_count);
            } else {
                ESP_LOGW(TAG, "和风预警响应缺少 alerts");
            }
            cJSON_Delete(root);
        } else {
            ESP_LOGW(TAG, "和风预警 JSON 解析失败");
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (city_epoch_.load() != epoch_snapshot) {
            ESP_LOGI(TAG, "城市配置在看板刷新期间已变更，放弃本次旧城市看板提交");
            return false;
        }
        bool board_changed = false;
        if (now_ok) {
            if (board_data_.icon != parsed_now.icon) {
                board_data_.icon = parsed_now.icon;
                board_changed = true;
            }
            if (board_data_.humidity != parsed_now.humidity) {
                board_data_.humidity = parsed_now.humidity;
                board_changed = true;
            }
        }
        if (has_daily) {
            for (int i = 0; i < parsed_daily_count; ++i) {
                board_data_.forecast[i] = std::move(parsed_daily[i]);
            }
            board_data_.forecast_count = parsed_daily_count;
            const WeatherForecastDay &today = board_data_.forecast[0];
            board_data_.temp_min = today.temp_min;
            board_data_.temp_max = today.temp_max;
            board_data_.wind_dir = today.wind_dir;
            board_data_.wind_scale = today.wind_scale;
            board_data_.sunrise = today.sunrise;
            board_data_.sunset = today.sunset;
            board_data_.advice.clear();
            board_data_.valid = true;
            board_changed = true;
        }
        if (has_air) {
            board_data_.aqi = std::move(fetched_aqi);
            board_data_.aqi_category = std::move(fetched_aqi_category);
            board_changed = true;
        }
        if (has_alerts) {
            for (int i = 0; i < 3; ++i) {
                board_data_.alerts[i] = (i < fetched_alert_count) ? fetched_alerts[i] : "";
            }
            board_data_.alert_count = fetched_alert_count;
            board_changed = true;
        }
        if (board_changed) {
            board_data_.valid = true;
            data_version_.fetch_add(1);
        }
    }
    if (now_ok) {
        ESP_LOGI(TAG, "和风天气自动更新完成: %s %s %s°C",
                 parsed_now.city.c_str(), parsed_now.text.c_str(),
                 parsed_now.temp.c_str());
    }
    return now_ok;
}

bool WeatherManager::parseWeatherJson(const char* json_data, WeatherData& out) {
    if (!json_data) return false;
    cJSON *root = cJSON_Parse(json_data);
    if (!root) {
        ESP_LOGW(TAG, "和风实时天气 JSON 解析失败");
        return false;
    }
    bool ok = false;
    cJSON *code = cJSON_GetObjectItem(root, "code");
    if (cJSON_IsString(code) && code->valuestring &&
        strcmp(code->valuestring, "200") == 0) {
        cJSON *now = cJSON_GetObjectItem(root, "now");
        if (cJSON_IsObject(now)) {
            std::string temp = WeatherJsonString(now, "temp");
            std::string text = WeatherJsonString(now, "text");
            std::string icon = WeatherJsonString(now, "icon");
            std::string humidity = WeatherJsonString(now, "humidity");
            if (!temp.empty() && !text.empty()) {
                out.temp = std::move(temp);
                out.text = std::move(text);
                out.icon = std::move(icon);
                out.humidity = std::move(humidity);
                out.valid = true;
                ok = true;
                ESP_LOGI(TAG, "和风实时天气: %s %s°C 湿度%s%%",
                         out.text.c_str(), out.temp.c_str(),
                         out.humidity.c_str());
            }
        }
    } else {
        const char *api_code = (cJSON_IsString(code) && code->valuestring)
                                   ? code->valuestring : "null";
        ESP_LOGW(TAG, "和风实时天气返回 code=%s", api_code);
    }
    cJSON_Delete(root);
    return ok;
}

void WeatherManager::setFixedCity(const std::string& city, bool refresh) {
    size_t begin = 0;
    size_t end = city.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(city[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(city[end - 1]))) --end;
    std::string fixed = TruncateUtf8(city.substr(begin, end - begin), 20);
    if (fixed.empty()) {
        ESP_LOGW(TAG, "固定城市名称为空，忽略本次设置");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (fixed == fixed_city_) {
            if (refresh) requestRefresh();
            return;
        }
        fixed_city_ = fixed;
        city_epoch_.fetch_add(1);
    }
    Settings settings("weather", true);
    settings.SetString("city", fixed);
    ESP_LOGI(TAG, "固定天气城市已保存: %s", fixed.c_str());
    if (refresh) requestRefresh();
}

void WeatherManager::clearFixedCity() {
    bool had_city = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        had_city = !fixed_city_.empty();
        fixed_city_.clear();
        if (had_city) {
            city_epoch_.fetch_add(1);
        }
    }
    Settings settings("weather", true);
    settings.EraseKey("city");
    if (had_city) {
        ESP_LOGI(TAG, "已清除固定天气城市，恢复 IP 自动定位");
    }
    requestRefresh();
}
