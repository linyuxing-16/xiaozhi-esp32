#include "sdkconfig.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <img_converters.h>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "board.h"
#include "display.h"
#include "esp32_camera.h"
#include "esp_timer.h"
#include "jpg/image_to_jpeg.h"
#include "lvgl_display.h"
#include "mcp_server.h"
#include "system_info.h"

#define TAG "Esp32Camera"

#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
#if CONFIG_XIAOZHI_CAMERA_HMIRROR
static constexpr bool kConfiguredHMirror = true;
#else
static constexpr bool kConfiguredHMirror = false;
#endif
#if CONFIG_XIAOZHI_CAMERA_VFLIP
static constexpr bool kConfiguredVFlip = true;
#else
static constexpr bool kConfiguredVFlip = false;
#endif
#endif

Esp32Camera::Esp32Camera(const camera_config_t& config) {
    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_camera_init failed with error 0x%x", err);
        return;
    }

    sensor_t* s = esp_camera_sensor_get();
    if (s) {
        if (s->id.PID == GC0308_PID) {
            s->set_hmirror(s, 0);  // Control camera mirror: 1 for mirror, 0 for normal
        }
#if CONFIG_XIAOZHI_CAMERA_MIRROR_CONFIGURED
        s->set_hmirror(s, kConfiguredHMirror ? 1 : 0);
        s->set_vflip(s, kConfiguredVFlip ? 1 : 0);
#endif
        ESP_LOGI(TAG, "Camera initialized: format=%d", config.pixel_format);
    }

    streaming_on_ = true;
}

Esp32Camera::~Esp32Camera() {
    // 先停推流线程，再回收摄像头资源
    StopStream();
    if (streaming_on_) {
        if (current_fb_) {
            esp_camera_fb_return(current_fb_);
            current_fb_ = nullptr;
        }
        if (encode_buf_) {
            heap_caps_free(encode_buf_);
            encode_buf_ = nullptr;
            encode_buf_size_ = 0;
        }
        esp_camera_deinit();
        streaming_on_ = false;
    }
}

void Esp32Camera::SetExplainUrl(const std::string& url, const std::string& token) {
    explain_url_ = url;
    explain_token_ = token;
}

bool Esp32Camera::Capture() {
    if (encoder_thread_.joinable()) {
        encoder_thread_.join();
    }

    if (!streaming_on_) {
        return false;
    }

    // Get the latest frame, discard old frames for real-time performance
    for (int i = 0; i < 2; i++) {
        if (current_fb_) {
            esp_camera_fb_return(current_fb_);
        }
        current_fb_ = esp_camera_fb_get();
        if (!current_fb_) {
            ESP_LOGE(TAG, "Camera capture failed");
            return false;
        }
    }

    // Prepare encode buffer for RGB565 format (with optional byte swapping)
    if (current_fb_->format == PIXFORMAT_RGB565) {
        size_t pixel_count = current_fb_->width * current_fb_->height;
        size_t data_size = pixel_count * 2;

        // Allocate or reallocate encode buffer if needed
        if (encode_buf_size_ < data_size) {
            if (encode_buf_) {
                heap_caps_free(encode_buf_);
            }
            encode_buf_ =
                (uint8_t*)heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (encode_buf_ == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate memory for encode buffer");
                encode_buf_size_ = 0;
                return false;
            }
            encode_buf_size_ = data_size;
        }

        // Copy data to encode buffer with optional byte swapping
        uint16_t* src = (uint16_t*)current_fb_->buf;
        uint16_t* dst = (uint16_t*)encode_buf_;
        if (swap_bytes_enabled_) {
            for (size_t i = 0; i < pixel_count; i++) {
                dst[i] = __builtin_bswap16(src[i]);
            }
        } else {
            memcpy(encode_buf_, current_fb_->buf, data_size);
        }

        // Allocate separate buffer for preview display
        uint8_t* preview_data =
            (uint8_t*)heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (preview_data != nullptr) {
            memcpy(preview_data, encode_buf_, data_size);
            auto display = Board::GetInstance().GetDisplay();
            if (display != nullptr) {
                display->SetPreviewImage(std::make_unique<LvglAllocatedImage>(
                    preview_data, data_size, current_fb_->width, current_fb_->height,
                    current_fb_->width * 2, LV_COLOR_FORMAT_RGB565));
            } else {
                heap_caps_free(preview_data);
            }
        }
    } else if (current_fb_->format == PIXFORMAT_JPEG) {
        // JPEG format preview usually requires decoding, skip preview display for now, just log
        ESP_LOGW(TAG, "JPEG capture success, len=%zu, but not supported for preview",
                 current_fb_->len);
    }

    ESP_LOGI(TAG, "Captured frame: %dx%d, len=%zu, format=%d", current_fb_->width,
             current_fb_->height, current_fb_->len, current_fb_->format);

    return true;
}

bool Esp32Camera::SetHMirror(bool enabled) {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) {
        return false;
    }
    s->set_hmirror(s, enabled ? 1 : 0);
    return true;
}

bool Esp32Camera::SetVFlip(bool enabled) {
    sensor_t* s = esp_camera_sensor_get();
    if (!s) {
        return false;
    }
    s->set_vflip(s, enabled ? 1 : 0);
    return true;
}

bool Esp32Camera::SetSwapBytes(bool enabled) {
    swap_bytes_enabled_ = enabled;
    return true;
}

bool Esp32Camera::StartStream(int fps, int width, int height) {
#if CONFIG_XIAOZHI_VIDEO_STREAM
    (void)width;  // 分辨率由板级 camera_config_t 决定，这里不重新配置传感器
    (void)height;

    if (!streaming_on_) {
        ESP_LOGE(TAG, "StartStream ignored: camera is not initialized");
        return false;
    }
    if (stream_running_.load()) {
        return true;
    }
    if (fps <= 0) {
        fps = 10;
    } else if (fps > 30) {
        fps = 30;
    }
    stream_fps_ = fps;

    stream_exit_done_.store(false);
    if (stream_thread_.joinable()) {
        stream_thread_.detach();  // 上一次的线程对象（已结束或仍在收尾），移交后不再管理
    }
    stream_running_.store(true);
    stream_thread_ = std::thread([this]() {
        int fail_count = 0;
        while (stream_running_.load()) {
            camera_fb_t* fb = esp_camera_fb_get();
            if (fb == nullptr) {
                // 取帧失败直接丢帧继续，避免刷屏日志
                if (fail_count++ < 3) {
                    ESP_LOGW(TAG, "Stream: camera frame fetch failed");
                }
                vTaskDelay(pdMS_TO_TICKS(1000 / stream_fps_));
                continue;
            }
            fail_count = 0;

            const uint32_t timestamp_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);

            if (fb->format == PIXFORMAT_JPEG) {
                // JPEG 直出：数据只在回调期间有效，调用者必须自行拷贝
                if (on_frame_) {
                    VideoFrame frame{fb->buf, fb->len, timestamp_ms};
                    on_frame_(frame);
                }
            } else if (fb->format == PIXFORMAT_RGB565 && swap_bytes_enabled_) {
                // RGB565 帧需要先交换字节序再编码（与 Capture() 的预览路径一致），
                // 否则 JPEG 解码后色度错乱（伪彩色块、亮度轮廓完好）。
                // 编码缓冲与 Capture() 共用 encode_buf_，由 stream_mutex_ 保护。
                std::lock_guard<std::mutex> lock(stream_mutex_);
                size_t pixel_count = (size_t)fb->width * (size_t)fb->height;
                size_t data_size = pixel_count * 2;
                if (encode_buf_size_ < data_size) {
                    if (encode_buf_) {
                        heap_caps_free(encode_buf_);
                        encode_buf_size_ = 0;
                    }
                    encode_buf_ =
                        (uint8_t*)heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (encode_buf_ == nullptr) {
                        ESP_LOGE(TAG, "Failed to allocate stream encode buffer");
                        esp_camera_fb_return(fb);
                        continue;
                    }
                    encode_buf_size_ = data_size;
                }
                uint16_t* src = (uint16_t*)fb->buf;
                uint16_t* dst = (uint16_t*)encode_buf_;
                for (size_t i = 0; i < pixel_count; i++) {
                    dst[i] = __builtin_bswap16(src[i]);
                }

                stream_jpeg_buf_.clear();
                bool ok = image_to_jpeg_cb(
                    encode_buf_, data_size, fb->width, fb->height, V4L2_PIX_FMT_RGB565, 80,
                    [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                        if (index == 0 && data != nullptr && len > 0) {
                            auto* out = static_cast<std::vector<uint8_t>*>(arg);
                            const auto* bytes = static_cast<const uint8_t*>(data);
                            out->insert(out->end(), bytes, bytes + len);
                        }
                        return len;
                    },
                    &stream_jpeg_buf_);
                if (ok && !stream_jpeg_buf_.empty() && on_frame_) {
                    VideoFrame frame{stream_jpeg_buf_.data(), stream_jpeg_buf_.size(), timestamp_ms};
                    on_frame_(frame);
                } else if (!ok) {
                    ESP_LOGW(TAG, "Stream: JPEG encode failed (RGB565 swapped)");
                }
            } else {
                // 非 JPEG 格式：复用现有软件编码器转成 JPEG 后回调
                v4l2_pix_fmt_t enc_fmt;
                bool format_supported = true;
                switch (fb->format) {
                    case PIXFORMAT_RGB565:
                        enc_fmt = V4L2_PIX_FMT_RGB565;
                        break;
                    case PIXFORMAT_YUV422:
                        enc_fmt = V4L2_PIX_FMT_YUYV;
                        break;
                    case PIXFORMAT_YUV420:
                        enc_fmt = V4L2_PIX_FMT_YUV420;
                        break;
                    case PIXFORMAT_GRAYSCALE:
                        enc_fmt = V4L2_PIX_FMT_GREY;
                        break;
                    case PIXFORMAT_RGB888:
                        enc_fmt = V4L2_PIX_FMT_RGB24;
                        break;
                    default:
                        format_supported = false;
                        break;
                }

                if (format_supported) {
                    std::lock_guard<std::mutex> lock(stream_mutex_);
                    stream_jpeg_buf_.clear();
                    bool ok = image_to_jpeg_cb(
                        fb->buf, fb->len, fb->width, fb->height, enc_fmt, 80,
                        [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                            if (index == 0 && data != nullptr && len > 0) {
                                auto* out = static_cast<std::vector<uint8_t>*>(arg);
                                const auto* bytes = static_cast<const uint8_t*>(data);
                                out->insert(out->end(), bytes, bytes + len);
                            }
                            return len;
                        },
                        &stream_jpeg_buf_);
                    if (ok && !stream_jpeg_buf_.empty() && on_frame_) {
                        VideoFrame frame{stream_jpeg_buf_.data(), stream_jpeg_buf_.size(),
                                         timestamp_ms};
                        on_frame_(frame);
                    } else if (!ok) {
                        ESP_LOGW(TAG, "Stream: JPEG encode failed (format=%d)", fb->format);
                    }
                }
            }

            esp_camera_fb_return(fb);
            vTaskDelay(pdMS_TO_TICKS(1000 / stream_fps_));
        }
        stream_exit_done_.store(true);
    });
    stream_thread_.detach();
    ESP_LOGI(TAG, "Video stream started at %d fps", stream_fps_);
    return true;
#else
    (void)fps;
    (void)width;
    (void)height;
    return false;
#endif  // CONFIG_XIAOZHI_VIDEO_STREAM
}

void Esp32Camera::StopStream() {
    // 注意：这里可能在主事件循环（非 pthread 任务）上下文中被调用。
    // ESP-IDF 6.0 的 pthread_self() 对未注册的任务会触发断言崩溃
    // （assert failed: pthread_self pthread.c:583），因此禁止在这里
    // 调用 std::thread::join() / std::this_thread::get_id()。
    // 采用 detached 模型：只清停止标志，轮询等待流线程自行退出。
    if (!stream_running_.exchange(false)) {
        return;  // 本来就没在跑
    }
    // 最多等 3 个帧周期（vTaskDelay 需要在任务上下文；此处必为任务上下文）
    for (int i = 0; i < 60 && !stream_exit_done_.load(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "Video stream stopped");
}

std::expected<std::string, std::string> Esp32Camera::Explain(const std::string& question) {
    if (explain_url_.empty()) {
        return std::unexpected("Image explain URL or token is not set");
    }

    if (current_fb_ == nullptr) {
        return std::unexpected("No camera frame captured");
    }

    // Create local JPEG queue
    QueueHandle_t jpeg_queue = xQueueCreate(40, sizeof(JpegChunk));
    if (jpeg_queue == nullptr) {
        ESP_LOGE(TAG, "Failed to create JPEG queue");
        return std::unexpected("Failed to create JPEG queue");
    }

    // Start encoding thread
    encoder_thread_ = std::thread([this, jpeg_queue]() {
        int64_t start_time = esp_timer_get_time();
        uint16_t w = current_fb_->width;
        uint16_t h = current_fb_->height;
        v4l2_pix_fmt_t enc_fmt;
        switch (current_fb_->format) {
            case PIXFORMAT_RGB565:
                enc_fmt = V4L2_PIX_FMT_RGB565;
                break;
            case PIXFORMAT_YUV422:
                enc_fmt = V4L2_PIX_FMT_YUYV;  // YUV422 is actually YUYV format
                break;
            case PIXFORMAT_YUV420:
                enc_fmt = V4L2_PIX_FMT_YUV420;
                break;
            case PIXFORMAT_GRAYSCALE:
                enc_fmt = V4L2_PIX_FMT_GREY;
                break;
            case PIXFORMAT_JPEG:
                enc_fmt = V4L2_PIX_FMT_JPEG;
                break;
            case PIXFORMAT_RGB888:
                enc_fmt = V4L2_PIX_FMT_RGB24;
                break;
            default:
                ESP_LOGE(TAG, "Unsupported pixel format: %d", current_fb_->format);
                JpegChunk chunk = {.data = nullptr, .len = 0};
                xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
                return;
        }

        // Use encode buffer for RGB565, otherwise use original frame buffer
        uint8_t* jpeg_src_buf = current_fb_->buf;
        size_t jpeg_src_len = current_fb_->len;
        if (current_fb_->format == PIXFORMAT_RGB565 && encode_buf_ != nullptr) {
            jpeg_src_buf = encode_buf_;
            jpeg_src_len = encode_buf_size_;
        }

        bool ok = image_to_jpeg_cb(
            jpeg_src_buf, jpeg_src_len, w, h, enc_fmt, 80,
            [](void* arg, size_t index, const void* data, size_t len) -> size_t {
                auto jpeg_queue = static_cast<QueueHandle_t>(arg);
                JpegChunk chunk = {.data = nullptr, .len = len};
                if (index == 0 && data != nullptr && len > 0) {
                    chunk.data = (uint8_t*)heap_caps_aligned_alloc(
                        16, len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                    if (chunk.data == nullptr) {
                        ESP_LOGE(TAG, "Failed to allocate %zu bytes for JPEG chunk", len);
                        chunk.len = 0;
                    } else {
                        memcpy(chunk.data, data, len);
                    }
                } else {
                    chunk.len = 0;  // Sentinel or error
                }
                xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
                return len;
            },
            jpeg_queue);

        if (!ok) {
            JpegChunk chunk = {.data = nullptr, .len = 0};
            xQueueSend(jpeg_queue, &chunk, portMAX_DELAY);
        }
        int64_t end_time = esp_timer_get_time();
        ESP_LOGI(TAG, "JPEG encoding time: %ld ms", int((end_time - start_time) / 1000));
    });

    auto drain_jpeg_queue = [this, jpeg_queue]() {
        JpegChunk chunk;
        while (xQueueReceive(jpeg_queue, &chunk, portMAX_DELAY) == pdPASS) {
            if (chunk.data != nullptr) {
                heap_caps_free(chunk.data);
            } else {
                break;
            }
        }
        encoder_thread_.join();
        vQueueDelete(jpeg_queue);
    };

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(3);
    std::string boundary = "----ESP32_CAMERA_BOUNDARY";

    http->SetHeader("Device-Id", SystemInfo::GetMacAddress().c_str());
    http->SetHeader("Client-Id", Board::GetInstance().GetUuid().c_str());
    if (!explain_token_.empty()) {
        http->SetHeader("Authorization", "Bearer " + explain_token_);
    }
    http->SetHeader("Content-Type", "multipart/form-data; boundary=" + boundary);
    http->SetHeader("Transfer-Encoding", "chunked");
    if (auto opened = http->Open("POST", explain_url_); !opened) {
        ESP_LOGE(TAG, "Failed to connect to explain URL: %s", opened.error().ToString().c_str());
        drain_jpeg_queue();
        return std::unexpected("Failed to connect to explain URL");
    }

    auto write_or_fail = [&http](const char* data, size_t size) -> bool {
        if (auto written = http->Write(data, size); !written) {
            ESP_LOGE(TAG, "Failed to upload photo: %s", written.error().ToString().c_str());
            return true;
        }
        return false;
    };

    {
        std::string question_field;
        question_field += "--" + boundary + "\r\n";
        question_field += "Content-Disposition: form-data; name=\"question\"\r\n";
        question_field += "\r\n";
        question_field += question + "\r\n";
        if (write_or_fail(question_field.c_str(), question_field.size())) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }
    {
        std::string file_header;
        file_header += "--" + boundary + "\r\n";
        file_header += "Content-Disposition: form-data; name=\"file\"; filename=\"camera.jpg\"\r\n";
        file_header += "Content-Type: image/jpeg\r\n";
        file_header += "\r\n";
        if (write_or_fail(file_header.c_str(), file_header.size())) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }

    size_t total_sent = 0;
    bool saw_terminator = false;
    while (true) {
        JpegChunk chunk;
        if (xQueueReceive(jpeg_queue, &chunk, portMAX_DELAY) != pdPASS) {
            ESP_LOGE(TAG, "Failed to receive JPEG chunk");
            break;
        }
        if (chunk.data == nullptr) {
            saw_terminator = true;
            break;
        }
        const bool write_failed = write_or_fail((const char*)chunk.data, chunk.len);
        heap_caps_free(chunk.data);
        if (write_failed) {
            drain_jpeg_queue();
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
        total_sent += chunk.len;
    }
    encoder_thread_.join();
    vQueueDelete(jpeg_queue);

    if (!saw_terminator || total_sent == 0) {
        ESP_LOGE(TAG, "JPEG encoder failed or produced empty output");
        return std::unexpected("Failed to encode image to JPEG");
    }

    {
        std::string multipart_footer;
        multipart_footer += "\r\n--" + boundary + "--\r\n";
        if (write_or_fail(multipart_footer.c_str(), multipart_footer.size())) {
            http->Close();
            return std::unexpected("Failed to upload photo");
        }
    }
    if (write_or_fail("", 0)) {
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    auto status_code = http->GetStatusCode();
    if (!status_code) {
        ESP_LOGE(TAG, "Failed to read HTTP status: %s", status_code.error().ToString().c_str());
        http->Close();
        return std::unexpected("Failed to upload photo");
    }
    if (*status_code != 200) {
        ESP_LOGE(TAG, "Failed to upload photo, status code: %d", *status_code);
        http->Close();
        return std::unexpected("Failed to upload photo");
    }

    std::string result = http->ReadAll();
    http->Close();

    size_t remain_stack_size = uxTaskGetStackHighWaterMark(nullptr);
    ESP_LOGI(TAG,
             "Explain image size=%dx%d, compressed size=%d, remain stack size=%d, question=%s\n%s",
             current_fb_->width, current_fb_->height, (int)total_sent, (int)remain_stack_size,
             question.c_str(), result.c_str());
    return result;
}
