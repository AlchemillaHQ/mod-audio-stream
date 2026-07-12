#include <string>
#include <cstring>
#include "mod_audio_stream.h"
#include "ws_client.h"
#include <switch_json.h>
#include <switch_buffer.h>
#include <atomic>
#include <cctype>
#include <vector>
#include <memory>
#include <mutex>
#include "base64.h"
#include <opus/opus.h>

#define FRAME_SIZE_8000  320 /* 1000x0.02 (20ms)= 160 x(16bit= 2 bytes) 320 frame size*/

class AudioStreamer {
public:
    // Factory
    static std::shared_ptr<AudioStreamer> create(
        const char* uuid, const char* wsUri, responseHandler_t callback, int deflate, int heart_beat,
        bool suppressLog, const char* extra_headers, const char* tls_cafile, const char* tls_keyfile, 
        const char* tls_certfile, bool tls_disable_hostname_validation) {

        std::shared_ptr<AudioStreamer> sp(new AudioStreamer(
            uuid, wsUri, callback, deflate, heart_beat,
            suppressLog, extra_headers, tls_cafile, tls_keyfile, 
            tls_certfile, tls_disable_hostname_validation
        ));

        sp->bindCallbacks(std::weak_ptr<AudioStreamer>(sp));

        sp->client.connect();

        return sp;
    }

    ~AudioStreamer()= default;

    void disconnect() {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "disconnecting...\n");
        client.disconnect();
    }

    bool isConnected() {
        return client.isConnected();
    }

    void writeBinary(uint8_t* buffer, size_t len) {
        if(!this->isConnected()) return;
        client.sendBinary(buffer, len);
    }

    void writeText(const char* text) {
        if(!this->isConnected()) return;
        client.sendMessage(text, strlen(text));
    }

    void markCleanedUp() {
        m_cleanedUp.store(true, std::memory_order_release);
        client.setMessageCallback({});
        client.setOpenCallback({});
        client.setErrorCallback({});
        client.setCloseCallback({});
    }

    bool isCleanedUp() const {
        return m_cleanedUp.load(std::memory_order_acquire);
    }

    void rawAudioActive(bool active) {
        m_rawAudioActive = active;
    }

    void setRawSampleRate(int rate) { m_rawSampleRate = rate; }

private:
    // Ctor
    AudioStreamer(
        const char* uuid, const char* wsUri, responseHandler_t callback, int deflate, int heart_beat,
        bool suppressLog, const char* extra_headers, const char* tls_cafile, const char* tls_keyfile, 
        const char* tls_certfile, bool tls_disable_hostname_validation
    ) : m_sessionId(uuid), m_notify(callback), m_suppress_log(suppressLog), 
        m_rawSampleRate(8000), m_rawAudioActive(false) {

        std::map<std::string, std::string> hdrs;
        TLSOptions tls;

        if (extra_headers) {
            cJSON *headers_json = cJSON_Parse(extra_headers);
            if (cJSON_IsObject(headers_json)) {
                cJSON *iterator = headers_json->child;
                while (iterator) {
                    bool validName = iterator->string && *iterator->string;
                    for (const char *p = iterator->string; validName && *p; ++p) {
                        validName = std::isalnum((unsigned char)*p) || *p == '-';
                    }
                    if (validName && cJSON_IsString(iterator) && iterator->valuestring != nullptr &&
                        !strchr(iterator->valuestring, '\r') && !strchr(iterator->valuestring, '\n')) {
                        hdrs[iterator->string] = iterator->valuestring;
                    }
                    iterator = iterator->next;
                }
            }
            if (headers_json) cJSON_Delete(headers_json);
        }

        client.setUrl(wsUri);

        if (tls_cafile) {
            tls.caFile = tls_cafile;
        }
        if (tls_keyfile) {
            tls.keyFile = tls_keyfile;
        }
        if (tls_certfile) {
            tls.certFile = tls_certfile;
        }
        tls.disableHostnameValidation = tls_disable_hostname_validation;
        client.setTLSOptions(tls);

        if (heart_beat)
            client.setPingInterval(heart_beat);

        if (!hdrs.empty())
            client.setHeaders(hdrs);
    }

    struct ProcessResult {
        switch_bool_t ok = SWITCH_FALSE;
        std::string rewrittenJsonData;
        std::vector<uint8_t> decodedAudio;
        int sampleRate = 8000;
        std::string audioDataType;
        std::vector<std::string> errors;
    };

    static inline void push_err(ProcessResult& out, const std::string& sid, const std::string& s) {
        out.errors.push_back("(" + sid + ") " + s);
    }

    void bindCallbacks(std::weak_ptr<AudioStreamer> wp) {
        client.setMessageCallback([wp](const std::string& message) {
            auto self = wp.lock();
            if (!self) return;
            if (self->isCleanedUp()) return;
            self->eventCallback(MESSAGE, message.c_str());
        });

        client.setOpenCallback([wp]() {
            auto self = wp.lock();
            if (!self) return;
            if (self->isCleanedUp()) return;

            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "status", "connected");
            char* json_str = cJSON_PrintUnformatted(root);

            self->eventCallback(CONNECT_SUCCESS, json_str);

            cJSON_Delete(root);
            switch_safe_free(json_str);
        });

        client.setErrorCallback([wp](int code, const std::string& msg) {
            auto self = wp.lock();
            if (!self) return;
            if (self->isCleanedUp()) return;

            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "status", "error");
            cJSON* message = cJSON_CreateObject();
            cJSON_AddNumberToObject(message, "code", code);
            cJSON_AddStringToObject(message, "error", msg.c_str());
            cJSON_AddItemToObject(root, "message", message);

            char* json_str = cJSON_PrintUnformatted(root);

            self->eventCallback(CONNECT_ERROR, json_str);

            cJSON_Delete(root);
            switch_safe_free(json_str);
        });

        client.setCloseCallback([wp](int code, const std::string& reason) {
            auto self = wp.lock();
            if (!self) return;
            if (self->isCleanedUp()) return;
            self->m_rawAudioActive = false;

            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "status", "disconnected");
            cJSON* message = cJSON_CreateObject();
            cJSON_AddNumberToObject(message, "code", code);
            cJSON_AddStringToObject(message, "reason", reason.c_str());
            cJSON_AddItemToObject(root, "message", message);

            char* json_str = cJSON_PrintUnformatted(root);

            self->eventCallback(CONNECTION_DROPPED, json_str);

            cJSON_Delete(root);
            switch_safe_free(json_str);
        });

        client.setBinaryCallback([wp](const void* data, size_t len) {
            auto self = wp.lock();
            if (!self) return;
            if (self->isCleanedUp()) return;
            self->onBinaryData(data, len);
        });
    }

    switch_media_bug_t *get_media_bug(switch_core_session_t *session) {
        switch_channel_t *channel = switch_core_session_get_channel(session);
        if(!channel) {
            return nullptr;
        }
        auto *bug = (switch_media_bug_t *) switch_channel_get_private(channel, MY_BUG_NAME);
        return bug;
    }

    inline void media_bug_close(switch_core_session_t *session) {
        auto *bug = get_media_bug(session);
        if(bug) {
            auto* tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);
            tech_pvt->close_requested = 1;
            switch_core_media_bug_close(&bug, SWITCH_FALSE);
        }
    }

    inline void send_initial_metadata(switch_core_session_t *session) {
        auto *bug = get_media_bug(session);
        if(bug) {
            auto* tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);
            if(tech_pvt && strlen(tech_pvt->initialMetadata) > 0) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG,
                                          "sending initial metadata %s\n", tech_pvt->initialMetadata);
                writeText(tech_pvt->initialMetadata);
            }
        }
    }

    void eventCallback(notifyEvent_t event, const char* message) {
        std::string msg = message ? message : "";

        // processing without holding a session
        ProcessResult pr;
        if (event == MESSAGE) {
            pr = processMessage(msg);
            if (pr.ok == SWITCH_TRUE) {
                msg = pr.rewrittenJsonData; // overwrite only on success
            }
        }

        switch_core_session_t* psession = switch_core_session_locate(m_sessionId.c_str());
        if (!psession) {
            return;
        }

        for (const auto& e : pr.errors) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_ERROR, "%s\n", e.c_str());
        }

        switch (event) {
            case CONNECT_SUCCESS:
                send_initial_metadata(psession);
                m_notify(psession, EVENT_CONNECT, msg.c_str());
                break;

            case CONNECTION_DROPPED:
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_INFO, "connection closed\n");
                m_notify(psession, EVENT_DISCONNECT, msg.c_str());
                if (switch_channel_var_true(switch_core_session_get_channel(psession), "STREAM_HANGUP_ON_DISCONNECT")) {
                    switch_channel_hangup(switch_core_session_get_channel(psession), SWITCH_CAUSE_NORMAL_TEMPORARY_FAILURE);
                }
                switch_core_session_rwunlock(psession);
                return;

            case CONNECT_ERROR:
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_INFO, "connection error\n");
                m_notify(psession, EVENT_ERROR, msg.c_str());
                if (switch_channel_var_true(switch_core_session_get_channel(psession), "STREAM_HANGUP_ON_DISCONNECT")) {
                    switch_channel_hangup(switch_core_session_get_channel(psession), SWITCH_CAUSE_NORMAL_TEMPORARY_FAILURE);
                }
                switch_core_session_rwunlock(psession);
                return;

            case MESSAGE:
                if (pr.ok == SWITCH_TRUE) {
                    if (pr.audioDataType == "raw" && pr.decodedAudio.empty()) {
                        // rawAudio metadata - configure binary stream
                        m_rawAudioActive = true;
                        m_rawSampleRate = pr.sampleRate;
                        m_notify(psession, EVENT_JSON, msg.c_str());
                    } else if (!pr.decodedAudio.empty()) {
                        switch_channel_t *ch = switch_core_session_get_channel(psession);
                        auto *media_bug = (switch_media_bug_t*) switch_channel_get_private(ch, MY_BUG_NAME);
                        if (media_bug) {
                            auto *tp = (private_t*) switch_core_media_bug_get_user_data(media_bug);
                            if (tp && tp->playback_enabled && tp->playback_buffer) {
                                switch_mutex_lock(tp->mutex);

                                const uint8_t *src = pr.decodedAudio.data();
                                size_t src_len = pr.decodedAudio.size();
                                std::vector<uint8_t> resampled;

                                // resample if source rate != channel rate
                                if (pr.sampleRate != tp->native_sampling && pr.sampleRate > 0 && src_len > 0) {
                                    if (!tp->playback_resampler ||
                                        tp->playback_sample_rate != pr.sampleRate) {
                                        if (tp->playback_resampler)
                                            speex_resampler_destroy(tp->playback_resampler);
                                        int err;
                                        tp->playback_resampler = speex_resampler_init(
                                            1, pr.sampleRate, tp->native_sampling, SWITCH_RESAMPLE_QUALITY, &err);
                                        if (err != 0) {
                                            tp->playback_resampler = nullptr;
                                            tp->playback_sample_rate = 0;
                                        } else {
                                            tp->playback_sample_rate = pr.sampleRate;
                                        }
                                    }
                                    if (tp->playback_resampler) {
                                        spx_uint32_t in_len  = (spx_uint32_t)(src_len / 2);
                                        spx_uint32_t out_len = (spx_uint32_t)(in_len * (uint64_t)tp->native_sampling / pr.sampleRate + 32);
                                        std::vector<spx_int16_t> out(out_len);
                                        speex_resampler_process_int(tp->playback_resampler, 0,
                                            (const spx_int16_t*)src, &in_len, out.data(), &out_len);
                                        if (out_len > 0) {
                                            size_t bytes = out_len * 2;
                                            resampled.assign((uint8_t*)out.data(), (uint8_t*)out.data() + bytes);
                                            src = resampled.data();
                                            src_len = bytes;
                                        }
                                    }
                                }

                                if (src_len <= switch_buffer_freespace(tp->playback_buffer) &&
                                    switch_buffer_write(tp->playback_buffer, src, src_len) == src_len) {
                                    tp->playback_in_response = 1;
                                    tp->playback_chunks_remaining += (int)(
                                        src_len / (tp->native_sampling * 2 * PLAYBACK_FRAME_MS / 1000)
                                    );
                                }
                                switch_mutex_unlock(tp->mutex);
                            }
                        }
                        m_notify(psession, EVENT_PLAY, msg.c_str());
                    } else {
                        m_notify(psession, EVENT_PLAY, msg.c_str());
                    }
                } else {
                    m_notify(psession, EVENT_JSON, msg.c_str());
                }

                if (!m_suppress_log) {
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(psession), SWITCH_LOG_DEBUG,
                                    "response: %s\n", msg.c_str());
                }
                break;
        }

        switch_core_session_rwunlock(psession);
    }

    void onBinaryData(const void* data, size_t len) {
        if (!m_rawAudioActive || !data || len == 0 || len > 1024 * 1024 || len % 2) return;

        switch_core_session_t* psession = switch_core_session_locate(m_sessionId.c_str());
        if (!psession) return;

        switch_channel_t *ch = switch_core_session_get_channel(psession);
        auto *media_bug = (switch_media_bug_t*) switch_channel_get_private(ch, MY_BUG_NAME);
        if (media_bug) {
            auto *tp = (private_t*) switch_core_media_bug_get_user_data(media_bug);
            if (tp && tp->playback_enabled && tp->playback_buffer) {
                switch_mutex_lock(tp->mutex);
                const uint8_t *src = static_cast<const uint8_t*>(data);
                size_t src_len = len;
                std::vector<uint8_t> resampled;

                if (m_rawSampleRate != tp->native_sampling && m_rawSampleRate > 0 && src_len > 0) {
                    if (!tp->playback_resampler ||
                        tp->playback_sample_rate != m_rawSampleRate) {
                        if (tp->playback_resampler)
                            speex_resampler_destroy(tp->playback_resampler);
                        int err;
                        tp->playback_resampler = speex_resampler_init(
                            1, m_rawSampleRate, tp->native_sampling, SWITCH_RESAMPLE_QUALITY, &err);
                        if (err != 0) {
                            tp->playback_resampler = nullptr;
                            tp->playback_sample_rate = 0;
                        } else {
                            tp->playback_sample_rate = m_rawSampleRate;
                        }
                    }
                    if (tp->playback_resampler) {
                        spx_uint32_t in_len  = (spx_uint32_t)(src_len / 2);
                        spx_uint32_t out_len = (spx_uint32_t)(in_len * (uint64_t)tp->native_sampling / m_rawSampleRate + 32);
                        std::vector<spx_int16_t> out(out_len);
                        speex_resampler_process_int(tp->playback_resampler, 0,
                            (const spx_int16_t*)src, &in_len, out.data(), &out_len);
                        if (out_len > 0) {
                            size_t bytes = out_len * 2;
                            resampled.assign((uint8_t*)out.data(), (uint8_t*)out.data() + bytes);
                            src = resampled.data();
                            src_len = bytes;
                        }
                    }
                }

                if (src_len <= switch_buffer_freespace(tp->playback_buffer) &&
                    switch_buffer_write(tp->playback_buffer, src, src_len) == src_len) {
                    tp->playback_in_response = 1;
                    tp->playback_chunks_remaining += (int)(
                        src_len / (tp->native_sampling * 2 * PLAYBACK_FRAME_MS / 1000)
                    );
                }
                switch_mutex_unlock(tp->mutex);
            }
        }

        switch_core_session_rwunlock(psession);
    }


    ProcessResult processMessage(const std::string& message) {
        ProcessResult out;

        // RAII
        using jsonPtr = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
        jsonPtr root(cJSON_Parse(message.c_str()), &cJSON_Delete);
        if (!root) return out;

        const char* jsonType = cJSON_GetObjectCstr(root.get(), "type");
        if (!jsonType) return out;

        if (std::strcmp(jsonType, "rawAudio") == 0) {
            cJSON* jd = cJSON_GetObjectItem(root.get(), "data");
            if (!cJSON_IsObject(jd)) return out;
            cJSON* rate = cJSON_GetObjectItem(jd, "sampleRate");
            if (!cJSON_IsNumber(rate) || rate->valuedouble != rate->valueint ||
                rate->valueint < 8000 || rate->valueint > 48000 || rate->valueint % 8000) return out;
            out.sampleRate = rate->valueint;
            out.audioDataType = "raw";
            out.ok = SWITCH_TRUE;
            return out;
        }

        if (std::strcmp(jsonType, "streamAudio") != 0) {
            return out; // not ours
        }

        cJSON* jsonData = cJSON_GetObjectItem(root.get(), "data");
        if (!jsonData) {
            push_err(out, m_sessionId, "processMessage - no data in streamAudio");
            return out;
        }

        const char* jsAudioDataType = cJSON_GetObjectCstr(jsonData, "audioDataType");
        if (!jsAudioDataType) jsAudioDataType = "";

        jsonPtr jsonAudio(cJSON_DetachItemFromObject(jsonData, "audioData"), &cJSON_Delete);

        if (!jsonAudio) {
            push_err(out, m_sessionId, "processMessage - streamAudio missing 'audioData' field");
            return out;
        }

        if (!cJSON_IsString(jsonAudio.get()) || !jsonAudio->valuestring) {
            push_err(out, m_sessionId, "processMessage - 'audioData' is not a string (expected base64 string)");
            return out;
        }

        // sampleRate (raw, opus)
        int sampleRate = 0;
        if (cJSON* jsonSampleRate = cJSON_GetObjectItem(jsonData, "sampleRate")) {
            sampleRate = jsonSampleRate->valueint;
        }

        bool isRaw   = (std::strcmp(jsAudioDataType, "raw") == 0);
        bool isPcmu  = (std::strcmp(jsAudioDataType, "pcmu") == 0);
        bool isPcma  = (std::strcmp(jsAudioDataType, "pcma") == 0);
        bool isOpus  = (std::strcmp(jsAudioDataType, "opus") == 0);

        if (!isRaw && !isPcmu && !isPcma && !isOpus) {
            push_err(out, m_sessionId, "processMessage - unsupported audio type: " + std::string(jsAudioDataType));
            return out;
        }

        if (isRaw && (sampleRate % 8000 != 0 || sampleRate < 8000 || sampleRate > 64000)) {
            push_err(out, m_sessionId, "processMessage - unsupported sample rate: " + std::to_string(sampleRate));
            return out;
        }

        if (strlen(jsonAudio->valuestring) > 1400000) {
            push_err(out, m_sessionId, "processMessage - audio payload exceeds 1 MiB limit");
            return out;
        }

        // base64 decode
        std::string decoded;
        try {
            decoded = base64_decode(jsonAudio->valuestring);
        } catch (const std::exception& e) {
            push_err(out, m_sessionId, "processMessage - base64 decode error: " + std::string(e.what()));
            return out;
        }

        // decode to PCM for playback
        if (isRaw) {
            if (decoded.empty() || decoded.size() % 2) {
                push_err(out, m_sessionId, "processMessage - raw L16 payload must be nonempty and even-sized");
                return out;
            }
            out.decodedAudio.assign(
                reinterpret_cast<const uint8_t*>(decoded.data()),
                reinterpret_cast<const uint8_t*>(decoded.data()) + decoded.size()
            );
            out.sampleRate = sampleRate;
            out.audioDataType = jsAudioDataType;
        } else if (isPcmu || isPcma) {
            std::vector<int16_t> pcm;
            pcm.reserve(decoded.size());
            for (unsigned char sample : decoded) {
                int value;
                if (isPcmu) {
                    sample = ~sample;
                    value = ((sample & 0x0f) << 3) + 0x84;
                    value <<= (sample & 0x70) >> 4;
                    value = (sample & 0x80) ? (0x84 - value) : (value - 0x84);
                } else {
                    sample ^= 0x55;
                    value = (sample & 0x0f) << 4;
                    int segment = (sample & 0x70) >> 4;
                    if (segment) value = (value + 0x108) << (segment - 1);
                    value = (sample & 0x80) ? value : -value;
                }
                pcm.push_back((int16_t)value);
            }
            out.decodedAudio.assign((const uint8_t*)pcm.data(), (const uint8_t*)pcm.data() + pcm.size() * sizeof(int16_t));
            out.sampleRate = 8000;
            out.audioDataType = "raw";
        } else if (isOpus) {
            int opus_err;
            OpusDecoder *dec = opus_decoder_create(48000, 1, &opus_err);
            if (dec && opus_err == OPUS_OK) {
                opus_int16 pcm_buf[5760];
                int frames = opus_decode(dec,
                    reinterpret_cast<const unsigned char*>(decoded.data()),
                    static_cast<opus_int32>(decoded.size()),
                    pcm_buf, 5760, 0);
                if (frames > 0) {
                    int bytes = frames * 2;
                    out.decodedAudio.assign(
                        reinterpret_cast<const uint8_t*>(pcm_buf),
                        reinterpret_cast<const uint8_t*>(pcm_buf) + bytes);
                }
                opus_decoder_destroy(dec);
            }
            out.sampleRate = 48000;
            out.audioDataType = "raw";
        }

        // build response JSON (audioData already detached, so it's excluded)
        char* jsonString = cJSON_PrintUnformatted(jsonData);
        if (!jsonString) {
            push_err(out, m_sessionId, "processMessage - cJSON_PrintUnformatted failed");
            return out;
        }

        out.rewrittenJsonData.assign(jsonString);
        std::free(jsonString);
        out.ok = SWITCH_TRUE;
        return out;
    }

private:
    std::string m_sessionId;
    responseHandler_t m_notify;
    WebSocketClient client;
    bool m_suppress_log;
    int m_rawSampleRate;
    bool m_rawAudioActive;
    std::atomic<bool> m_cleanedUp{false};
};


namespace {

    switch_status_t stream_data_init(private_t *tech_pvt, switch_core_session_t *session, char *wsUri,
                                     uint32_t sampling, int desiredSampling, int channels, char *metadata, responseHandler_t responseHandler,
                                     int deflate, int heart_beat, bool suppressLog, int rtp_packets, const char* extra_headers,
                                     const char *tls_cafile, const char *tls_keyfile, const char *tls_certfile, 
                                     bool tls_disable_hostname_validation, bool playback_enabled)
    {
        int err; //speex

        switch_memory_pool_t *pool = switch_core_session_get_pool(session);

        memset(tech_pvt, 0, sizeof(private_t));

        strncpy(tech_pvt->sessionId, switch_core_session_get_uuid(session), MAX_SESSION_ID);
        strncpy(tech_pvt->ws_uri, wsUri, MAX_WS_URI);
        tech_pvt->sampling = desiredSampling;
        tech_pvt->native_sampling = (int)sampling;
        tech_pvt->responseHandler = responseHandler;
        tech_pvt->rtp_packets = rtp_packets;
        tech_pvt->channels = channels;
        tech_pvt->audio_paused = 0;

        if (metadata) {
            switch_copy_string(tech_pvt->initialMetadata, metadata, sizeof(tech_pvt->initialMetadata));
        }

        //size_t buflen = (FRAME_SIZE_8000 * desiredSampling / 8000 * channels * 1000 / RTP_PERIOD * BUFFERED_SEC);
        const size_t buflen = (FRAME_SIZE_8000 * desiredSampling / 8000 * channels * rtp_packets);
        
        auto sp = AudioStreamer::create(tech_pvt->sessionId, wsUri, responseHandler, deflate, heart_beat,
                                        suppressLog, extra_headers, tls_cafile, tls_keyfile,
                                        tls_certfile, tls_disable_hostname_validation);

        // STREAM_SAMPLE_RATE channel var as default for raw binary mode
        const char* rawSampleRateVar = switch_channel_get_variable(
            switch_core_session_get_channel(session), "STREAM_SAMPLE_RATE");
        if (rawSampleRateVar) {
            int rate = atoi(rawSampleRateVar);
            if (rate >= 8000 && rate % 8000 == 0) sp->setRawSampleRate(rate);
        }

        tech_pvt->pAudioStreamer = new std::shared_ptr<AudioStreamer>(sp);

        switch_mutex_init(&tech_pvt->mutex, SWITCH_MUTEX_NESTED, pool);
        
        if (switch_buffer_create(pool, &tech_pvt->sbuffer, buflen) != SWITCH_STATUS_SUCCESS) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                "%s: Error creating switch buffer.\n", tech_pvt->sessionId);
            return SWITCH_STATUS_FALSE;
        }

        // playback buffer: pre-allocate for PLAYBACK_BUFFER_SECONDS of audio
        tech_pvt->playback_enabled = playback_enabled ? 1 : 0;
        if (tech_pvt->playback_enabled) {
            size_t playback_buflen = sampling * 2 * PLAYBACK_BUFFER_SECONDS; // 16-bit mono
            if (switch_buffer_create(pool, &tech_pvt->playback_buffer, playback_buflen) != SWITCH_STATUS_SUCCESS) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR,
                    "%s: Error creating playback buffer.\n", tech_pvt->sessionId);
                return SWITCH_STATUS_FALSE;
            }
            tech_pvt->playback_sample_rate = (int)sampling;
            tech_pvt->playback_seq = 0;
            tech_pvt->playback_chunks_remaining = 0;
            tech_pvt->playback_resampler = nullptr;
        }

        if (desiredSampling != sampling) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) resampling from %u to %u\n", tech_pvt->sessionId, sampling, desiredSampling);
            tech_pvt->resampler = speex_resampler_init(channels, sampling, desiredSampling, SWITCH_RESAMPLE_QUALITY, &err);
            if (0 != err) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Error initializing resampler: %s.\n", speex_resampler_strerror(err));
                return SWITCH_STATUS_FALSE;
            }
        }
        else {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) no resampling needed for this call\n", tech_pvt->sessionId);
        }

        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) stream_data_init\n", tech_pvt->sessionId);

        return SWITCH_STATUS_SUCCESS;
    }

    void destroy_tech_pvt(private_t* tech_pvt) {
        switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "%s destroy_tech_pvt\n", tech_pvt->sessionId);
        if (tech_pvt->playback_resampler) {
            speex_resampler_destroy(tech_pvt->playback_resampler);
            tech_pvt->playback_resampler = nullptr;
        }
        if (tech_pvt->resampler) {
            speex_resampler_destroy(tech_pvt->resampler);
            tech_pvt->resampler = nullptr;
        }
        if (tech_pvt->mutex) {
            switch_mutex_destroy(tech_pvt->mutex);
            tech_pvt->mutex = nullptr;
        }
    }

}

#include "stream_utils.h"

extern "C" {
    switch_status_t stream_session_send_text(switch_core_session_t *session, char* text) {
        switch_channel_t *channel = switch_core_session_get_channel(session);
        auto *bug = (switch_media_bug_t*) switch_channel_get_private(channel, MY_BUG_NAME);
        if (!bug) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "stream_session_send_text failed because no bug\n");
            return SWITCH_STATUS_FALSE;
        }
        auto *tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);

        if (!tech_pvt) return SWITCH_STATUS_FALSE;

        std::shared_ptr<AudioStreamer> streamer;

        switch_mutex_lock(tech_pvt->mutex);

        if (tech_pvt->pAudioStreamer) {
            auto sp_wrap = static_cast<std::shared_ptr<AudioStreamer>*>(tech_pvt->pAudioStreamer);
            if (sp_wrap && *sp_wrap) {
                streamer = *sp_wrap; // copy shared_ptr
            }
        }

        switch_mutex_unlock(tech_pvt->mutex);

        if (streamer) {
            streamer->writeText(text);
            return SWITCH_STATUS_SUCCESS;
        }

        return SWITCH_STATUS_FALSE;
    }

    switch_status_t stream_session_pauseresume(switch_core_session_t *session, int pause) {
        switch_channel_t *channel = switch_core_session_get_channel(session);
        auto *bug = (switch_media_bug_t*) switch_channel_get_private(channel, MY_BUG_NAME);
        if (!bug) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "stream_session_pauseresume failed because no bug\n");
            return SWITCH_STATUS_FALSE;
        }
        auto *tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);

        if (!tech_pvt) return SWITCH_STATUS_FALSE;

        switch_core_media_bug_flush(bug);
        tech_pvt->audio_paused = pause;
        return SWITCH_STATUS_SUCCESS;
    }

    switch_status_t stream_session_init(switch_core_session_t *session,
                                        responseHandler_t responseHandler,
                                        uint32_t samples_per_second,
                                        char *wsUri,
                                        int sampling,
                                        int channels,
                                        char* metadata,
                                        void **ppUserData)
    {
        int deflate = 0, heart_beat = 0;
        bool suppressLog = false;
        const char* buffer_size;
        const char* extra_headers;
        int rtp_packets = 1; //20ms burst
        const char* tls_cafile = NULL;;
        const char* tls_keyfile = NULL;;
        const char* tls_certfile = NULL;;
        bool tls_disable_hostname_validation = false;

        switch_channel_t *channel = switch_core_session_get_channel(session);

        if (switch_channel_var_true(channel, "STREAM_MESSAGE_DEFLATE")) {
            deflate = 1;
        }

        if (switch_channel_var_true(channel, "STREAM_SUPPRESS_LOG")) {
            suppressLog = true;
        }

        tls_cafile = switch_channel_get_variable(channel, "STREAM_TLS_CA_FILE");
        tls_keyfile = switch_channel_get_variable(channel, "STREAM_TLS_KEY_FILE");
        tls_certfile = switch_channel_get_variable(channel, "STREAM_TLS_CERT_FILE");

        if (switch_channel_var_true(channel, "STREAM_TLS_DISABLE_HOSTNAME_VALIDATION")) {
            tls_disable_hostname_validation = true;
        }

        const char* heartBeat = switch_channel_get_variable(channel, "STREAM_HEART_BEAT");
        if (heartBeat) {
            char *endptr;
            long value = strtol(heartBeat, &endptr, 10);
            if (*endptr == '\0' && value <= INT_MAX && value >= INT_MIN) {
                heart_beat = (int) value;
            }
        }

        if ((buffer_size = switch_channel_get_variable(channel, "STREAM_BUFFER_SIZE"))) {
            int bSize = atoi(buffer_size);
            if(bSize % 20 != 0) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "%s: Buffer size of %s is not a multiple of 20ms. Using default 20ms.\n",
                                  switch_channel_get_name(channel), buffer_size);
            } else if(bSize >= 20){
                rtp_packets = bSize/20;
            }
        }

        extra_headers = switch_channel_get_variable(channel, "STREAM_EXTRA_HEADERS");

        bool playback_enabled = switch_channel_var_true(channel, "STREAM_PLAYBACK");

        // allocate per-session tech_pvt
        auto* tech_pvt = (private_t *) switch_core_session_alloc(session, sizeof(private_t));

        if (!tech_pvt) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "error allocating memory!\n");
            return SWITCH_STATUS_FALSE;
        }
        if (SWITCH_STATUS_SUCCESS != stream_data_init(tech_pvt, session, wsUri, samples_per_second, sampling, channels, 
                                                        metadata, responseHandler, deflate, heart_beat, suppressLog, rtp_packets, 
                                                        extra_headers, tls_cafile, tls_keyfile, tls_certfile, tls_disable_hostname_validation,
                                                         playback_enabled)) {
            destroy_tech_pvt(tech_pvt);
            return SWITCH_STATUS_FALSE;
        }

        *ppUserData = tech_pvt;

        return SWITCH_STATUS_SUCCESS;
    }

    switch_bool_t stream_frame(switch_media_bug_t *bug) {
        auto *tech_pvt = (private_t *)switch_core_media_bug_get_user_data(bug);
        if (!tech_pvt) return SWITCH_TRUE;
        if (tech_pvt->audio_paused || tech_pvt->cleanup_started) return SWITCH_TRUE;
        
        std::shared_ptr<AudioStreamer> streamer;
        std::vector<std::vector<uint8_t>> pending_send;

        if (switch_mutex_trylock(tech_pvt->mutex) != SWITCH_STATUS_SUCCESS) {
            return SWITCH_TRUE;
        }

        if (!tech_pvt->pAudioStreamer) {
            switch_mutex_unlock(tech_pvt->mutex);
            return SWITCH_TRUE;
        }

        auto sp_ptr = static_cast<std::shared_ptr<AudioStreamer>*>(tech_pvt->pAudioStreamer);
        if (!sp_ptr || !(*sp_ptr)) {
            switch_mutex_unlock(tech_pvt->mutex);
            return SWITCH_TRUE;
        }

        streamer = *sp_ptr;

        auto *resampler = tech_pvt->resampler;
        const int channels = tech_pvt->channels;
        const int rtp_packets = tech_pvt->rtp_packets;

        if (nullptr == resampler) {
            
            uint8_t data_buf[SWITCH_RECOMMENDED_BUFFER_SIZE];
            switch_frame_t frame = {};
            frame.data = data_buf;
            frame.buflen = SWITCH_RECOMMENDED_BUFFER_SIZE;

            while (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
                if (!frame.datalen) {
                    continue;
                }

                if (rtp_packets == 1) {
                    pending_send.emplace_back((uint8_t*)frame.data, (uint8_t*)frame.data + frame.datalen);
                    continue;
                }

                size_t freespace = switch_buffer_freespace(tech_pvt->sbuffer);
                
                if (freespace >= frame.datalen) {
                    switch_buffer_write(tech_pvt->sbuffer, static_cast<uint8_t *>(frame.data), frame.datalen);
                }

                if (switch_buffer_freespace(tech_pvt->sbuffer) == 0) {
                    switch_size_t inuse = switch_buffer_inuse(tech_pvt->sbuffer);
                    if (inuse > 0) {
                        std::vector<uint8_t> tmp(inuse);
                        switch_buffer_read(tech_pvt->sbuffer, tmp.data(), inuse);
                        switch_buffer_zero(tech_pvt->sbuffer);
                        pending_send.emplace_back(std::move(tmp));
                    }
                }
            }
            
        } else {

            uint8_t data[SWITCH_RECOMMENDED_BUFFER_SIZE];
            switch_frame_t frame = {};
            frame.data = data;
            frame.buflen = SWITCH_RECOMMENDED_BUFFER_SIZE;

            while (switch_core_media_bug_read(bug, &frame, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS) {
                if(!frame.datalen) {
                    continue;
                }

                const size_t freespace = switch_buffer_freespace(tech_pvt->sbuffer);
                spx_uint32_t in_len = frame.samples;
                spx_uint32_t out_len = (freespace / (tech_pvt->channels * sizeof(spx_int16_t)));
                
                if(out_len == 0) {
                    if(freespace == 0) {
                        switch_size_t inuse = switch_buffer_inuse(tech_pvt->sbuffer);
                        if (inuse > 0) {
                            std::vector<uint8_t> tmp(inuse);
                            switch_buffer_read(tech_pvt->sbuffer, tmp.data(), inuse);
                            switch_buffer_zero(tech_pvt->sbuffer);
                            pending_send.emplace_back(std::move(tmp));
                        }
                    }
                    continue;
                }

                std::vector<spx_int16_t> out;
                out.resize((size_t)out_len * (size_t)channels);

                if(channels == 1) {
                    speex_resampler_process_int(resampler,
                                    0,
                                    (const spx_int16_t *)frame.data,
                                    &in_len,
                                    out.data(),
                                    &out_len);
                } else {
                    speex_resampler_process_interleaved_int(resampler,
                                    (const spx_int16_t *)frame.data,
                                    &in_len,
                                    out.data(),
                                    &out_len);
                }

                if(out_len > 0) {
                    const size_t bytes_written = (size_t)out_len * (size_t)channels * sizeof(spx_int16_t);

                    if (rtp_packets == 1) { //20ms packet
                        const uint8_t* p = (const uint8_t*)out.data();
                        pending_send.emplace_back(p, p + bytes_written);
                        continue;
                    }

                    if (bytes_written <= switch_buffer_freespace(tech_pvt->sbuffer)) {
                        switch_buffer_write(tech_pvt->sbuffer, (const uint8_t *)out.data(), bytes_written);
                    }
                }

                if (switch_buffer_freespace(tech_pvt->sbuffer) == 0) {
                    switch_size_t inuse = switch_buffer_inuse(tech_pvt->sbuffer);
                    if (inuse > 0) {
                        std::vector<uint8_t> tmp(inuse);
                        switch_buffer_read(tech_pvt->sbuffer, tmp.data(), inuse);
                        switch_buffer_zero(tech_pvt->sbuffer);
                        pending_send.emplace_back(std::move(tmp));
                    }
                }
            }
        }
        
        switch_mutex_unlock(tech_pvt->mutex);
    
        if (!streamer || !streamer->isConnected()) return SWITCH_TRUE;

        for (auto &chunk : pending_send) {
            if (!chunk.empty()) {
                streamer->writeBinary(chunk.data(), chunk.size());
            }
        }

        return SWITCH_TRUE;
    }

    switch_status_t stream_session_destroy(switch_core_session_t *session, private_t **ppUserData) {
        if (!ppUserData || !*ppUserData) return SWITCH_STATUS_FALSE;
        private_t *tech_pvt = *ppUserData;
        *ppUserData = nullptr;

        std::shared_ptr<AudioStreamer>* sp_wrap = static_cast<std::shared_ptr<AudioStreamer>*>(tech_pvt->pAudioStreamer);
        tech_pvt->pAudioStreamer = nullptr;

        if (sp_wrap) {
            if (*sp_wrap) {
                (*sp_wrap)->markCleanedUp();
                (*sp_wrap)->disconnect();
            }
            delete sp_wrap;
        }

        destroy_tech_pvt(tech_pvt);
        return SWITCH_STATUS_SUCCESS;
    }

    switch_status_t stream_session_cleanup(switch_core_session_t *session, char* text, int channelIsClosing) {
        switch_channel_t *channel = switch_core_session_get_channel(session);
        auto *bug = (switch_media_bug_t*) switch_channel_get_private(channel, MY_BUG_NAME);
        if(bug)
        {
            auto* tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);
            if (!tech_pvt) {
                switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "stream_session_cleanup: no user data\n");
                return SWITCH_STATUS_FALSE;
            }
            char sessionId[MAX_SESSION_ID];
            strcpy(sessionId, tech_pvt->sessionId);

            std::shared_ptr<AudioStreamer>* sp_wrap = nullptr;
            std::shared_ptr<AudioStreamer> streamer;

            switch_mutex_lock(tech_pvt->mutex);

            if (tech_pvt->cleanup_started) {
                switch_mutex_unlock(tech_pvt->mutex);
                return SWITCH_STATUS_SUCCESS;
            }
            tech_pvt->cleanup_started = 1;

            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "(%s) stream_session_cleanup\n", sessionId);

            switch_channel_set_private(channel, MY_BUG_NAME, nullptr);

            sp_wrap = static_cast<std::shared_ptr<AudioStreamer>*>(tech_pvt->pAudioStreamer);
            tech_pvt->pAudioStreamer = nullptr;

            if (sp_wrap && *sp_wrap) {
                streamer = *sp_wrap;
            }

            switch_mutex_unlock(tech_pvt->mutex);

            if (sp_wrap) {
                delete sp_wrap;
                sp_wrap = nullptr;
            }

            if(streamer) {
                if (text) streamer->writeText(text);
                
                streamer->markCleanedUp();
                streamer->disconnect();
            }

            destroy_tech_pvt(tech_pvt);

            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "(%s) stream_session_cleanup: connection closed\n", sessionId);
            return SWITCH_STATUS_SUCCESS;
        }

        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "stream_session_cleanup: no bug - websocket connection already closed\n");
        return SWITCH_STATUS_FALSE;
    }

    static void fire_playback_event(switch_core_session_t *session, private_t *tech_pvt, 
                                     const char *event_type, int seq, int size, int remaining, int total) {
        cJSON *root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "event", event_type);
        if (seq >= 0) cJSON_AddNumberToObject(root, "seq", seq);
        if (size >= 0) cJSON_AddNumberToObject(root, "size", size);
        if (remaining >= 0) cJSON_AddNumberToObject(root, "remaining", remaining);
        if (total >= 0) cJSON_AddNumberToObject(root, "total_chunks", total);
        char *json_str = cJSON_PrintUnformatted(root);
        
        tech_pvt->responseHandler(session, EVENT_PLAYBACK, json_str);
        
        cJSON_Delete(root);
        switch_safe_free(json_str);
    }

    switch_bool_t stream_frame_write(switch_media_bug_t *bug) {
        auto *tech_pvt = (private_t *)switch_core_media_bug_get_user_data(bug);
        if (!tech_pvt) return SWITCH_TRUE;
        if (!tech_pvt->playback_enabled || tech_pvt->playback_paused) return SWITCH_TRUE;
        if (tech_pvt->cleanup_started) return SWITCH_TRUE;

        // Fast path: nothing queued for playback — skip mutex entirely
        if (!tech_pvt->playback_in_response) return SWITCH_TRUE;

        if (switch_mutex_trylock(tech_pvt->mutex) != SWITCH_STATUS_SUCCESS) {
            return SWITCH_TRUE;
        }

        if (!tech_pvt->playback_buffer) {
            switch_mutex_unlock(tech_pvt->mutex);
            return SWITCH_TRUE;
        }

        // 20ms frame size in bytes (16-bit mono at channel sample rate)
        size_t frame_bytes = tech_pvt->native_sampling * 2 * PLAYBACK_FRAME_MS / 1000;

        if (switch_buffer_inuse(tech_pvt->playback_buffer) >= frame_bytes) {
            uint8_t frame_buf[4096];
            switch_size_t read = (switch_size_t)frame_bytes;
            if (read > sizeof(frame_buf)) read = sizeof(frame_buf);
            
            switch_buffer_read(tech_pvt->playback_buffer, frame_buf, read);

            // get direct pointer to the core's write-replace frame
            switch_frame_t *rframe = switch_core_media_bug_get_write_replace_frame(bug);
            int replaced = 0;
            if (rframe && rframe->datalen >= read) {
                memcpy(rframe->data, frame_buf, read);
                rframe->datalen = (uint32_t)read;
                replaced = 1;
            } else if (!tech_pvt->playback_in_response) {
                // Log only once per response cycle — not on every silent write frame
                static int warn_count = 0;
                if (warn_count++ < 3) {
                    switch_core_session_t *s = switch_core_media_bug_get_session(bug);
                    switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(s), SWITCH_LOG_WARNING,
                        "stream_frame_write: rframe=%s datalen=%u need=%zu (no audio to inject yet?)\n",
                        rframe ? "ok" : "NULL",
                        rframe ? rframe->datalen : 0, read);
                }
            }

            if (replaced) {
                tech_pvt->playback_seq++;
                tech_pvt->playback_chunks_remaining--;
                switch_core_session_t *session = switch_core_media_bug_get_session(bug);
                fire_playback_event(session, tech_pvt, "chunk_played",
                    tech_pvt->playback_seq, (int)read,
                    tech_pvt->playback_chunks_remaining, -1);

                if (tech_pvt->playback_chunks_remaining <= 0) {
                    tech_pvt->playback_in_response = 0;
                    fire_playback_event(session, tech_pvt, "queue_completed",
                        -1, -1, -1, tech_pvt->playback_seq);
                    tech_pvt->playback_seq = 0;
                }
            }
        } else {
            tech_pvt->playback_in_response = 0;
        }

        switch_mutex_unlock(tech_pvt->mutex);
        return SWITCH_TRUE;
    }

    switch_status_t stream_session_break(switch_core_session_t *session) {
        switch_channel_t *channel = switch_core_session_get_channel(session);
        auto *bug = (switch_media_bug_t*) switch_channel_get_private(channel, MY_BUG_NAME);
        if (!bug) {
            switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "stream_session_break failed because no bug\n");
            return SWITCH_STATUS_FALSE;
        }
        auto *tech_pvt = (private_t*) switch_core_media_bug_get_user_data(bug);
        if (!tech_pvt) return SWITCH_STATUS_FALSE;

        switch_mutex_lock(tech_pvt->mutex);

        if (tech_pvt->playback_buffer) {
            switch_buffer_zero(tech_pvt->playback_buffer);
        }
        if (tech_pvt->playback_resampler) {
            speex_resampler_reset_mem(tech_pvt->playback_resampler);
        }
        tech_pvt->playback_in_response = 0;
        tech_pvt->playback_seq = 0;
        tech_pvt->playback_chunks_remaining = 0;

        switch_core_session_t *s = switch_core_media_bug_get_session(bug);
        fire_playback_event(s, tech_pvt, "queue_completed", -1, -1, -1, 0);

        switch_mutex_unlock(tech_pvt->mutex);

        switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_INFO, "playback queue broken\n");
        return SWITCH_STATUS_SUCCESS;
    }
}
