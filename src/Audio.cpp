
/*****************************************************************************************************************************************************
    audio.cpp

    Created on: 28.10.2018                                                                                                  */
char audioI2SVers[] = "\
    Version 4.0.1v                                                                                                                         ";
/*  Updated on: Dec 27, 2026

    Author: Wolle (schreibfaul1)
    Audio library for ESP32, ESP32-S3 or ESP32-P4
    IDF Vers. >= V5 is mandoaory
    PSRAM is mandatory
    external DAC is mandatory

*****************************************************************************************************************************************************/

#include "Audio.h"
#if __has_include("rom/miniz.h")
    #include "rom/miniz.h" // tinfl in the chip's ROM (ESP-IDF 5)
    #define AUDIO_HAS_TINFL 1
#elif __has_include("miniz.h")
    #include "miniz.h" // the same in esp_rom (ESP-IDF 6)
    #define AUDIO_HAS_TINFL 1
#else
    #define AUDIO_HAS_TINFL 0
#endif
#include "aac_decoder/aac_decoder.h"
#include "common/base64.hpp"
#include "flac_decoder/flac_decoder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mp3_decoder/mp3_decoder.h"
#include "opus_decoder/opus_decoder.h"
#include "vorbis_decoder/vorbis_decoder.h"
#include "wav_decoder/wav_decoder.h"

// constants
constexpr size_t m_frameSizeWav = 4096;
constexpr size_t m_frameSizeMP3 = 18000;         //  more than one icy-metaint
constexpr size_t m_frameSizeAAC = 18000;         //  more than one icy-metaint
constexpr size_t m_frameSizeFLAC = UINT16_MAX;   // max ogg size
constexpr size_t m_frameSizeOPUS = UINT16_MAX;   // max ogg size
constexpr size_t m_frameSizeVORBIS = UINT16_MAX; // OGG length is normally 4080 bytes, but can be reach 64KB in the metadata block
constexpr size_t m_outbuffSize = 4608 * 2;
constexpr size_t m_resamplesBuffSize = m_outbuffSize * 8; // SRmin: 6KHz -> SRmax: 48K

constexpr size_t AUDIO_STACK_SIZE = 4100;

// static allocations for Audio task
StaticTask_t __attribute__((unused)) xAudioTaskBuffer;
StackType_t __attribute__((unused))  xAudioStack[AUDIO_STACK_SIZE];
//-------------------------------------------------------------------------------------------------------------------
// weak default implementation - can be overridden by user
__attribute__((weak)) void audio_process_i2s(int32_t* outBuff, int16_t validSamples, bool* continueI2S) {
    // Default: do nothing. User can provide their own implementation to process audio data.
}
__attribute__((weak)) void audio_process_raw_samples(int32_t* outBuff, int16_t validSamples) {
    // Default: do nothing. User can provide their own implementation to process audio data.
}
//-------------------------------------------------------------------------------------------------------------------
bool IRAM_ATTR Audio::i2s_tx_sent_callback(i2s_chan_handle_t handle, i2s_event_data_t* event, void* user_ctx) {
    Audio* audio = static_cast<Audio*>(user_ctx);
    audio->m_dmaSentDesc.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// 📌📌📌  A U D I O   📌📌📌
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
ps_ptr<char> Audio::log_begin(const char* path, int line, const char* func, const char* color) {
    ps_ptr<char> logStr = path;
    while (logStr.contains("/")) { logStr.remove_before('/', false); }
    logStr.appendf(":{} {}] ", line, func ? func : "");
    logStr.insert("[", 0);
    logStr.append(color);
    return logStr;
}

void Audio::log_end(uint8_t level, ps_ptr<char>& logStr) {
    logStr.append(ANSI_ESC_RESET);

    msg_t msg;
    msg.msg = logStr.get();
    const char* tag[7] = {"", "LOGE", "LOGW", "LOGI", "LOGD", "LOGV", ""};
    msg.s = tag[level];
    msg.e = Audio::evt_log;

    if (audio_info_callback)
        audio_info_callback(msg);
    else {
        if (level == 1)
            printf(ANSI_ESC_RED "%s\n" ANSI_ESC_RESET, logStr.c_get());
        else if (level == 2)
            printf(ANSI_ESC_YELLOW "%s\n" ANSI_ESC_RESET, logStr.c_get());
        else if (level == 3)
            printf(ANSI_ESC_GREEN "%s\n" ANSI_ESC_RESET, logStr.c_get());
        else if (level == 4)
            printf(ANSI_ESC_CYAN "%s\n" ANSI_ESC_RESET, logStr.c_get());
        else
            printf(ANSI_ESC_WHITE "%s\n" ANSI_ESC_RESET, logStr.c_get());
    }
    logStr.reset();
}

Audio::Audio(uint8_t i2sPort) : bt_source(this, &Audio::bt_info_callback) {

    m_f_I2S_init = false;
    mutex_audioTask = xSemaphoreCreateMutex();
    mutex_audioTaskIsDecoding = xSemaphoreCreateMutex();
    m_i2s_items.i2s_num = i2sPort; // i2s port number

    i2s_event_callbacks_t cbs = {};

    setRequestPolicy(POLICY_CURRENT);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
Audio::~Audio() {
    stopSong();
    setDefaults();

    i2s_channel_disable(m_i2s_tx_handle);
    i2s_del_channel(m_i2s_tx_handle);
    stopAudioTask();
    dsps_fft2r_deinit_fc32();
    vSemaphoreDelete(mutex_audioTask);
    vSemaphoreDelete(mutex_audioTaskIsDecoding);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::destroy_decoder() {
    if (m_decoder && m_decoder->isValid()) {
        info(*this, Audio::evt_info, "{}Decoder has been destroyed", m_decoder->whoIsIt());
        m_decoder->reset();
        m_decoder.reset();
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
std::unique_ptr<Decoder> Audio::createDecoder(const std::string& type) {
    destroy_decoder();
    if (type == "MP3") return std::make_unique<MP3Decoder>(*this);
    if (type == "FLAC") return std::make_unique<FlacDecoder>(*this);
    if (type == "OPUS") return std::make_unique<OpusDecoder>(*this);
    if (type == "AAC") return std::make_unique<AACDecoder>(*this);
    if (type == "VORBIS") return std::make_unique<VorbisDecoder>(*this);
    if (type == "WAV") return std::make_unique<WavDecoder>(*this);
    return nullptr;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::initInBuff() {
    if (!InBuff.isInitialized()) {
        size_t size = InBuff.init();
        if (size > 0) { info(*this, Audio::evt_info, "inputBufferSize: {} bytes", size - 1); }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
esp_err_t Audio::I2Sstart() {
    zeroI2Sbuff();
    esp_err_t err = ESP_FAIL;
    if (!m_f_i2s_channel_enabled) {
        m_dmaSentAtEnable = m_dmaSentDesc.load(std::memory_order_relaxed);
        err = i2s_channel_enable(m_i2s_tx_handle);
        if (err == ESP_OK) m_f_i2s_channel_enabled = true;
        m_dmaWritePending = false;
    }
    return err;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
esp_err_t Audio::I2Sstop() {
    m_outBuff.clear();       // Clear OutputBuffer
    m_resamplesBuff.clear(); // Clear m_resamplesBuff
    esp_err_t err = ESP_FAIL;
    if (m_f_i2s_channel_enabled) err = i2s_channel_disable(m_i2s_tx_handle);
    m_f_i2s_channel_enabled = false;
    return err;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::zeroI2Sbuff() {
    uint8_t buff[2] = {0, 0}; // From IDF V5 there is no longer the zero_dma_buff() function.
    size_t  bytes_loaded = 0; // As a replacement, we write a small amount of zeros in the buffer and thus reset the entire buffer.
    i2s_channel_preload_data(m_i2s_tx_handle, buff, 2, &bytes_loaded);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setDefaults() {
    stopSong();
    initInBuff(); // initialize InputBuffer if not already done

    InBuff.reset();
    SamplesBuff.reset();
    m_streamTitle.reset();
    m_streamURL.reset();
    m_playlistBuff.reset();
    m_m3u8_host.reset();
    m_cab.reset();
    m_cat.reset();
    m_content_type.reset();
    m_sbyt.reset();

    m_outBuff.clear();       // Clear OutputBuffer
    m_resamplesBuff.clear(); // Clear ResamplesBuff
    m_syltTimeStamp.clear();
    memset(m_audio_items.state_biquad, 0, sizeof(m_audio_items.state_biquad)); // clear biquad history

    m_playlistURL.clear();
    m_playlistURL.shrink_to_fit();
    m_playlistContent.clear();
    m_playlistContent.shrink_to_fit();
    m_syltLines.clear();
    m_syltLines.shrink_to_fit();
    m_linesWithURL.clear();
    m_linesWithURL.shrink_to_fit();
    m_linesWithEXTINF.clear();
    m_linesWithEXTINF.shrink_to_fit();

    client.stop();
    clientsecure.stop();
    m_plClient.stop();
    m_plClientSecure.stop();
    m_plHost.reset();
    m_segHost.reset();
    m_f_lastRequestPl = false;
    m_f_hlsOneConnection = false;
    m_f_plFirstDone = false;
    m_f_useOther = false;
    m_f_failoverTried = false;
    m_plFailovers = 0;
    m_segFailovers = 0;
    m_client = static_cast<TCP_Client*>(&client); /* default to *something* so that no NULL deref can happen */

    m_f_timeout = false;
    m_f_chunked = false; // Assume not chunked
    m_f_contentGzip = false;
    m_f_firstmetabyte = false;
    m_f_playing = false;
    m_f_tts = false;
    m_f_firstCall = true;             // InitSequence for processWebstream and processLocalFile
    m_pplM3U8.firstCall = true;       // InitSequence for parsePlaylist_M3U8
    m_f_firstPlayCall = true;         // InitSequence for playAudioData
    m_f_firstChunkCall = true;        // InitSequence for playChunk
    m_f_firstCacheSamplesCall = true; // InitSequence for cacheSamples
    m_f_first_vu_call = true;         // InitSequence for calculateVUlevel
    m_f_first_fft_call = true;        // InitSequence for calculateSpectrum
    m_f_firstLoop = true;
    m_f_unsync = false;   // set within ID3 tag but not used
    m_f_exthdr = false;   // ID3 extended header
    m_f_rtsp = false;     // RTSP (m3u8)stream
    m_f_m3u8data = false; // set again in processM3U8entries() if necessary
    m_f_continue = false;
    m_f_ts = false;
    m_f_ogg = false;
    m_f_m4aID3dataAreRead = false;
    m_f_stream = false;
    m_f_decode_ready = false;
    m_f_eof = false;
    m_f_ID3v1TagFound = false;
    m_f_lockInBuffer = false;
    m_f_stopRequested = false;
    m_f_restartRequested = false;
    m_f_acceptRanges = false;
    m_f_connectionClose = false;
    m_f_allDataReceived = false;
    m_f_haveNewFilePos = false;
    m_f_alternative_user_agent = false;

    m_codec = CODEC_NONE;
    m_dataMode = AUDIO_NONE;
    m_streamType = ST_NONE;
    m_playlistFormat = FORMAT_NONE;
    m_m3u8Codec = CODEC_AAC;

    m_audioCurrentTime = 0;
    m_resumeFilePos = -1;
    m_audioDataStart = 0;
    m_audioDataSize = 0;
    m_audioFileSize = 0;
    m_samples_since_start = 0;

    m_nominal_bitrate = 0;
    m_avr_bitrate = 0;
    m_total_samples_in_file = 0;
    m_avr_samples_in_file = 0;
    m_audio_file_duration = 0;
    m_avr_file_duration = 0;

    m_bytesNotConsumed = 0; // counts all not decodable bytes
    m_chunkcount = 0;       // for chunked streams
    m_LFcount = 0;          // For end of header detection
    m_controlCounter = 0;   // Status within readID3data() and readWaveHeader()
    m_channels = 2;         // assume stereo
    m_ID3Size = 0;
    m_M4A_chConfig = 0;
    m_M4A_objectType = 0;
    m_M4A_sampleRate = 0;
    m_lastGranulePosition = 0;
    m_validSamples = 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setConnectionTimeout(uint16_t timeout_ms, uint16_t timeout_ms_ssl) {
    if (timeout_ms) m_timeout_ms = timeout_ms;
    if (timeout_ms_ssl) m_timeout_ms_ssl = timeout_ms_ssl;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setRequestPolicy(const RequestPolicy& policy) {
    // Takes effect with the next connecttohost(). The texts are copied.
    auto copy = [this](ps_ptr<char>& to, const char* from) {
        if (from && strcmp(from, UA_LIBRARY) == 0)
            to.assignf("{}/{}", UA_LIBRARY, getVersion());
        else if (from && from[0])
            to.assign(from);
        else
            to.reset();
    };
    copy(m_policy.userAgent, policy.userAgent ? policy.userAgent : UA_BROWSER);
    copy(m_policy.userAgentFollowUp, policy.userAgentFollowUp);
    copy(m_policy.userAgentRetry, policy.userAgentRetry);
    copy(m_policy.extraHeaders, policy.extraHeaders);
    if (m_policy.extraHeaders.valid() && !m_policy.extraHeaders.ends_with("\r\n")) m_policy.extraHeaders.append("\r\n");
    m_policy.rangeOnFirst = policy.rangeOnFirst;
    m_policy.rangeOnFollowUp = policy.rangeOnFollowUp;
    m_policy.hlsExtraConnection = policy.hlsExtraConnection;
    clientsecure.setCertCheck(policy.certCheck);
    m_plClientSecure.setCertCheck(policy.certCheck);

    // The proxy, written as programs usually write one: "http://host:port". The scheme says what kind of proxy it is:
    // "http" (also meant by an address without a scheme) is an ordinary HTTP proxy, without a port 3128; "ssl" is a proxy that
    // makes the encrypted connection to the server itself, without a port 8787.
    const char* proxy = policy.proxy;
    m_policy.proxyDoesTls = false;
    if (proxy && strncmp(proxy, "http://", 7) == 0) {
        proxy += 7;
    } else if (proxy && strncmp(proxy, "ssl://", 6) == 0) {
        proxy += 6;
        m_policy.proxyDoesTls = true;
    } else if (proxy && strstr(proxy, "://")) {
        AUDIO_LOG_ERROR("The proxy {} is of a kind that is not supported, streams connect directly", proxy);
        proxy = nullptr;
    }
    copy(m_policy.proxyHost, proxy);
    m_policy.proxyPort = m_policy.proxyDoesTls ? PROXY_PORT_SSL : PROXY_PORT;
    if (m_policy.proxyHost.valid()) {
        int slash = m_policy.proxyHost.index_of('/');
        if (slash >= 0) m_policy.proxyHost.get()[slash] = '\0';
        int colon = m_policy.proxyHost.last_index_of(':');
        if (colon > 0) {
            m_policy.proxyPort = static_cast<uint16_t>(atoi(m_policy.proxyHost.get() + colon + 1));
            m_policy.proxyHost.get()[colon] = '\0';
        }
    }
    // only an ordinary proxy is asked for tunnels; the other kind never sees a TLS connection from here
    clientsecure.setProxy(m_policy.proxyDoesTls ? nullptr : m_policy.proxyHost.c_get(), m_policy.proxyPort);
    m_plClientSecure.setProxy(m_policy.proxyDoesTls ? nullptr : m_policy.proxyHost.c_get(), m_policy.proxyPort);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::connectClient(const char* host, uint16_t port) {
    // Connects m_client to the stream's server, or to the proxy that stands in for it. An ordinary HTTP proxy stands in for http
    // streams (an https stream gets its tunnel in TCP_ClientSecure); a proxy of the "ssl" kind stands in for every stream, and
    // the connection to it is never encrypted. The proxy is then asked with the whole address in the request line (proxyPrefix).
    if (m_policy.proxyHost.valid() && (m_policy.proxyDoesTls || !m_f_ssl)) {
        m_client = (m_client == &m_plClient || m_client == &m_plClientSecure) ? &m_plClient : &client;
        return m_client->connect(m_policy.proxyHost.get(), m_policy.proxyPort, m_timeout_ms);
    }
    return m_client->connect(host, port, m_f_ssl ? m_timeout_ms_ssl : m_timeout_ms);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
const char* Audio::proxyPrefix(const char* rqh_host) {
    // what stands between "GET " and the path: nothing, or the scheme and host when a proxy is asked for the stream:
    // "http://host", and for a proxy that makes the encrypted connection itself also "https://host"
    if (!m_policy.proxyHost.valid() || (m_f_ssl && !m_policy.proxyDoesTls)) return "";
    m_policy.requestPrefix.assignf("{}://{}", m_f_ssl ? "https" : "http", rqh_host);
    return m_policy.requestPrefix.c_get();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::appendPolicyHeaders(ps_ptr<char>& rqh, bool followUp) {
    // the part of a request that the RequestPolicy decides: Range, User-Agent and the application's own lines
    const char* user_agent = m_policy.userAgent.c_get();
    if (followUp && m_policy.userAgentFollowUp.valid()) user_agent = m_policy.userAgentFollowUp.c_get();
    if (followUp && m_f_alternative_user_agent && m_policy.userAgentRetry.valid()) user_agent = m_policy.userAgentRetry.c_get();

    bool range = followUp ? m_policy.rangeOnFollowUp : m_policy.rangeOnFirst;
    if (m_policy.extraHeaders.valid() && m_policy.extraHeaders.index_of_icase("range:") >= 0) range = false; // the application sends its own
    if (range) rqh.append("Range: bytes=0-\r\n");
    rqh.append("Accept: */*\r\n");
    rqh.appendf("User-Agent: {}\r\n", user_agent);
    if (m_policy.extraHeaders.valid()) rqh.append(m_policy.extraHeaders.c_get());
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

/*
    Text to speech API provides a speech endpoint based on our TTS (text-to-speech) model.
    More info: https://platform.openai.com/docs/guides/text-to-speech/text-to-speech

    Request body:
    model (string) [Required] - One of the available TTS models: tts-1 or tts-1-hd
    input (string) [Required] - The text to generate audio for. The maximum length is 4096 characters.
    instructions (string) [Optional] - A description of the desired characteristics of the generated audio.
    voice (string) [Required] - The voice to use when generating the audio. Supported voices are alloy, echo, fable, onyx, nova, and shimmer.
    response_format (string) [Optional] - Defaults to mp3. The format to audio in. Supported formats are mp3, opus, aac, and flac.
    speed (number) [Optional] - Defaults to 1. The speed of the generated audio. Select a value from 0.25 to 4.0. 1.0 is the default.

    Usage: audio.openai_speech(OPENAI_API_KEY, "tts-1", input, instructions, "shimmer", "mp3", "1");
*/
bool Audio::openai_speech(const char* api_key, const char* model, const char* input, const char* instructions, const char* voice, const char* response_format, const char* speed) {
    ps_ptr<char> host;
    host.assign("api.openai.com");
    char path[] = "/v1/audio/speech";

    if (!input || *input == '\0') {
        AUDIO_LOG_WARN("input text is empty");
        stopSong();
        return false;
    }

    auto clean = [](const char* input) -> ps_ptr<char> {
        ps_ptr<char> in;
        if (!input) return in;
        in = input;

        in.replace("\\", "\\\\"); // first!
        in.replace("\"", "\\\"");
        in.replace("\n", "\\n");
        in.replace("\r", "\\r");
        in.replace("\t", "\\t");
        in.replace("\b", "\\b");
        in.replace("\f", "\\f");
        return in;
    };

    setDefaults();
    m_f_ssl = true;

    ps_ptr<char> input_clean = clean(input);
    ps_ptr<char> instructions_clean = clean(instructions);

    ps_ptr<char> post_body = {};
    post_body.reserve(4096);
    post_body.assignf("{\"model\":\"{}\","
                      "\"stream\":true,"
                      "\"input\":\"{}\","
                      "\"instructions\":\"{}\","
                      "\"voice\":\"{}\","
                      "\"response_format\":\"{}\","
                      "\"speed\":{}}",
                      model, input_clean, instructions_clean, voice, response_format, speed);

    ps_ptr<char> http_request = {};
    http_request.reserve(post_body.strlen() + 300);
    http_request.assignf("POST {} HTTP/1.1\r\n"
                         "Host: {}\r\n"
                         "Authorization: Bearer {}\r\n"
                         "Accept-Encoding: identity;q=1,*;q=0\r\n"
                         "User-Agent: nArija/1.0\r\n"
                         "Content-Type: application/json; charset=utf-8\r\n"
                         "Content-Length: {}\r\n\r\n"
                         "{}\r\n",
                         path, host, api_key, post_body.strlen(), post_body);

    bool res = true;
    int  port = 443;
    m_client = &clientsecure;

    uint32_t t = millis();
    info(*this, Audio::evt_info, "Connect to: \"{}\"", host.get());
    res = m_client->connect(host.get(), port, m_timeout_ms_ssl);
    if (res) {
        uint32_t dt = millis() - t;
        m_lastHost.assign(host.get());
        m_currentHost.clone_from(host);
        info(*this, Audio::evt_info, "{} has been established in {} ms", m_f_ssl ? "SSL" : "Connection", dt);
        m_f_running = true;
    }

    m_expectedCodec = CODEC_NONE;
    m_expectedPlsFmt = FORMAT_NONE;

    if (res) {
        m_client->print(http_request.c_get());
        if (strcmp(response_format, "mp3") == 0) m_expectedCodec = CODEC_MP3;
        if (strcmp(response_format, "opus") == 0) m_expectedCodec = CODEC_OPUS;
        if (strcmp(response_format, "aac") == 0) m_expectedCodec = CODEC_AAC;
        if (strcmp(response_format, "flac") == 0) m_expectedCodec = CODEC_FLAC;

        m_dataMode = HTTP_RESPONSE_HEADER;
        m_f_tts = true;
    } else {
        AUDIO_LOG_WARN("Request {} failed!", host.get());
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
audiolib::hwoe_t Audio::dismantle_host(const char* host) {
    if (!host) return {};

    audiolib::hwoe_t result;

    const char* p = host;

    // 🔐 1. SSL check
    if (strncmp(p, "https://", 8) == 0) {
        result.ssl = true;
        p += 8;
    } else if (strncmp(p, "http://", 7) == 0) {
        result.ssl = false;
        p += 7;
    } else { // No valid scheme -> error or acceptance http
        result.ssl = false;
    }

    // ❓ 2. extract host (from p to ':' or '/' or '?')
    const char* host_start = p;
    const char* port_sep = strchr(p, ':');
    const char* path_sep = strchr(p, '/');
    const char* query_sep = strchr(p, '?');

    const char* host_end = p + strlen(p); // default: end of string
    if (port_sep && port_sep < host_end) host_end = port_sep;
    if (path_sep && path_sep < host_end) host_end = path_sep;
    if (query_sep && query_sep < host_end) host_end = query_sep;
    result.hwoe.copy_from(host_start, host_end - host_start);
    result.rqh_host.clone_from(result.hwoe);

    // ❓ 3. extract port
    result.port = result.ssl ? 443 : 80; // default
    if (port_sep && (!path_sep || port_sep < path_sep)) {
        result.port = atoi(port_sep + 1);
        result.rqh_host.appendf(":{}", result.port);
    }

    // ❓ 4. extract extension (path)
    if (path_sep) {
        const char* path_start = path_sep + 1;
        const char* path_end = query_sep ? query_sep : host + strlen(host);
        result.extension.copy_from(path_start, path_end - path_start);
    }

    // ❓ 5. extract query string
    if (query_sep) { result.query_string.assign(query_sep + 1); }

    return result;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::connecttohost(const char* host, const char* user, const char* pwd) { // user and pwd for authentification only, can be empty

    ps_ptr<char> c_host = host; // copy of host
    ps_ptr<char> c_user = user; // copy of user
    ps_ptr<char> c_pwd = pwd;   // copy of password

    if (!c_host.valid()) {
        AUDIO_LOG_ERROR("Hostaddress is empty");
        stopSong();
        return false;
    }

    c_host.trim();

    if (c_host.strlen() < 8) {
        AUDIO_LOG_ERROR("Hostaddress is too short");
        stopSong();
        return false;
    }

    if (c_host.strlen() > 2048) {
        AUDIO_LOG_ERROR("Hostaddress is too long");
        stopSong();
        return false;
    } // max length in Chrome DevTools

    bool     res = false;   // return value
    uint16_t port = 0;      // port number
    uint16_t authLen = 0;   // length of authorization
    uint32_t timestamp = 0; // timeout surveillance

    ps_ptr<char> hwoe;         // host without extension
    ps_ptr<char> rqh_host;     // host for request header
    ps_ptr<char> extension;    // extension
    ps_ptr<char> query_string; // parameter
    ps_ptr<char> path;         // extension + '?' + parameter
    ps_ptr<char> rqh;          // request header

    auto dismantledHost = dismantle_host(c_host.get());

    //  https://edge.live.mp3.mdn.newmedia.nacamar.net:8000/ps-charivariwb/livestream.mp3;?user=ps-charivariwb;&pwd=ps-charivariwb-------
    //      |   |                                     |    |                              |
    //      |   |                                     |    |                              |             (query string)
    //  ssl?|   |<-----host without extension-------->|port|<----- --extension----------->|<-first parameter->|<-second parameter->.......
    //                                                     |
    //                                                     |<-----------------------------path------------------------------------>......

    m_f_ssl = dismantledHost.ssl;
    port = dismantledHost.port;
    hwoe = dismantledHost.hwoe.c_get();
    rqh_host = dismantledHost.rqh_host.c_get();
    extension = dismantledHost.extension.c_get();
    query_string = dismantledHost.query_string.c_get();

    if (query_string.strlen()) extension.appendf("?{}", query_string);
    path = urlencode(extension.get(), true);

    // optional basic authorization
    if (c_user.valid() && c_pwd.valid()) authLen = c_user.strlen() + c_pwd.strlen();
    ps_ptr<char> authorization;
    ps_ptr<char> toEncode;
    authorization.calloc(base64_encode_expected_len(authLen + 1) + 1, "authorization");
    if (authLen > 0) {
        toEncode.assignf("{}:{}", c_user, c_pwd);
        b64encode((const char*)toEncode.get(), toEncode.strlen(), authorization.get());
    }

    setDefaults();

    rqh.assignf("GET {}/{}", proxyPrefix(rqh_host.c_get()), path);
    rqh.append(" HTTP/1.1\r\n");
    rqh.appendf("Host: {}\r\n", rqh_host);
    rqh.append("Icy-MetaData:1\r\n");
    rqh.append("Pragma: no-cache\r\n");
    rqh.append("Cache-Control: no-cache\r\n");
    appendPolicyHeaders(rqh, false);
    if (authLen > 0) {
        rqh.append("Authorization: Basic ");
        rqh.append(authorization);
        rqh.append("\r\n");
    }
    rqh.append("Accept-Encoding: identity;q=1,*;q=0\r\n");
    rqh.append("Connection: keep-alive\r\n\r\n");

    if (m_f_ssl) {
        m_client = &clientsecure;
        if (port == 80) port = 443;
    } else {
        m_client = &client;
    }

    timestamp = millis();

    info(*this, Audio::evt_info, "connect to: \"{}\" on port {} path \"/{}\"", hwoe.get(), port, path.get());
    res = connectClient(hwoe.get(), port);

    m_expectedCodec = CODEC_NONE;
    m_expectedPlsFmt = FORMAT_NONE;

    if (res) {
        uint32_t dt = millis() - timestamp;
        info(*this, Audio::evt_info, "{} has been established in {} ms", m_f_ssl ? "SSL" : "Connection", dt);
        m_f_running = true;
        m_client->print(rqh.get());
        if (extension.ends_with_icase(".mp3")) m_expectedCodec = CODEC_MP3;
        if (extension.ends_with_icase(".aac")) m_expectedCodec = CODEC_AAC;
        if (extension.ends_with_icase(".wav")) m_expectedCodec = CODEC_WAV;
        if (extension.ends_with_icase(".m4a")) m_expectedCodec = CODEC_M4A;
        if (extension.ends_with_icase(".ogg")) m_expectedCodec = CODEC_OGG;
        if (extension.ends_with_icase(".flac")) m_expectedCodec = CODEC_FLAC;
        if (extension.ends_with_icase("-flac")) m_expectedCodec = CODEC_FLAC;
        if (extension.ends_with_icase(".opus")) m_expectedCodec = CODEC_OPUS;
        if (extension.ends_with_icase("/opus")) m_expectedCodec = CODEC_OPUS;
        if (extension.ends_with_icase(".asx")) m_expectedPlsFmt = FORMAT_ASX;
        if (extension.ends_with_icase(".m3u")) m_expectedPlsFmt = FORMAT_M3U;
        if (extension.ends_with_icase(".pls")) m_expectedPlsFmt = FORMAT_PLS;
        if (extension.contains(".m3u8")) m_expectedPlsFmt = FORMAT_M3U8;

        m_currentHost = c_host;
        m_segHost.clone_from(c_host); // the connection of client/clientsecure now belongs to this host
        m_lastHost = c_host;
        info(*this, Audio::evt_lasthost, "{}", m_lastHost.c_get());
        m_dataMode = HTTP_RESPONSE_HEADER; // Handle header
        m_streamType = ST_WEBSTREAM;
    } else {
        AUDIO_LOG_ERROR("Request \"{}\" failed!", c_host.get());
        m_f_running = false;
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// HLS failover: is the other connection of the pair open to the server of the current request? Then use it once for this request.
bool Audio::hlsFailover(const char* why) {
    if (m_policy.hlsExtraConnection != HLS_EXTRA_CONN_ALWAYS || m_f_hlsOneConnection || m_f_failoverTried || !m_currentHost.valid()) return false;
    const bool    otherIsPl = !m_f_lastRequestPl;
    ps_ptr<char>& otherHost = otherIsPl ? m_plHost : m_segHost;
    const bool    otherOpen = otherIsPl ? (m_plClient.connected() || m_plClientSecure.connected()) : (client.connected() || clientsecure.connected());
    if (!otherOpen || !otherHost.valid()) return false;
    auto cur = dismantle_host(m_currentHost.get());
    auto oth = dismantle_host(otherHost.get());
    if (!(cur.hwoe == oth.hwoe && cur.port == oth.port && cur.ssl == oth.ssl)) return false;
    if (m_f_lastRequestPl) {
        m_plClient.stop();
        m_plClientSecure.stop();
    } else {
        client.stop();
        clientsecure.stop();
    } // the connection that failed
    m_f_failoverTried = true;
    info(*this, Audio::evt_info, "HLS: request failed ({}), using the other connection", why);
    uint8_t& inARow = m_f_lastRequestPl ? m_plFailovers : m_segFailovers;
    if (++inARow >= 2) { // the same connection failed twice in a row: one connection for the rest of this stream
        m_plClient.stop();
        m_plClientSecure.stop();
        m_plHost.reset();
        m_f_hlsOneConnection = true;
        info(*this, Audio::evt_info, "HLS: an extra connection is not possible, using one connection");
        return true; // the request goes again over the remaining connection
    }
    m_f_useOther = true;
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::httpPrint(const char* host) {

    ps_ptr<char> c_host = host; // copy of host

    if (!c_host.valid() || !c_host.strlen()) { // nullptr or empty string
        AUDIO_LOG_ERROR("Hostaddress is empty");
        stopSong();
        return false;
    }

    uint16_t     port = 0;     // port number
    ps_ptr<char> hwoe;         // host without extension
    ps_ptr<char> rqh_host;     // host in request header
    ps_ptr<char> extension;    // extension
    ps_ptr<char> query_string; // parameter
    ps_ptr<char> path;         // extension + '?' + parameter
    ps_ptr<char> rqh;          // request header
    ps_ptr<char> cur_hwoe;     // m_currenthost without extension

    c_host.trim();
    auto dismantledHost = dismantle_host(c_host.get());

    //  https://edge.live.mp3.mdn.newmedia.nacamar.net:8000/ps-charivariwb/livestream.mp3;?user=ps-charivariwb;&pwd=ps-charivariwb-------
    //      |   |                                     |    |                              |
    //      |   |                                     |    |                              |             (query string)
    //  ssl?|   |<-----host without extension-------->|port|<----- --extension----------->|<-first parameter->|<-second parameter->.......
    //                                                     |
    //                                                     |<-----------------------------path------------------------------------------->

    m_f_ssl = dismantledHost.ssl;
    port = dismantledHost.port;
    hwoe = dismantledHost.hwoe;
    rqh_host = dismantledHost.rqh_host;
    extension = dismantledHost.extension;
    query_string = dismantledHost.query_string;

    if (query_string.strlen()) extension.appendf("?{}", query_string);
    path = urlencode(extension.get(), true);

    // HLS: the media playlist has a connection of its own, beside the connection for the segments (m_policy.hlsExtraConnection).
    // The segments often come from another server, and with one connection every change between playlist and segment closed it and
    // opened a new one. Each pair of connections keeps its own record of the last request (m_plHost, m_segHost), whatever the
    // playlist format is at the moment: stopSong() resets the format, and a retry must not take one server's connection for another's.
    const bool f_hls2 = m_policy.hlsExtraConnection != HLS_EXTRA_CONN_NEVER && !m_f_hlsOneConnection && m_playlistFormat == FORMAT_M3U8;
    bool       f_pl = f_hls2 && m_m3u8_host.valid() && c_host.equals(m_m3u8_host.get());
    if (f_pl) {
        auto       seg = dismantle_host(m_segHost.valid() ? m_segHost.get() : "");
        const bool sameServer = seg.hwoe == hwoe && seg.port == port && seg.ssl == m_f_ssl; // the playlist is on the server of the segments
        if (m_policy.hlsExtraConnection == HLS_EXTRA_CONN_OTHER_HOST) {
            if (sameServer) f_pl = false; // one connection serves both
        } else if (!m_f_plFirstDone) {    // HLS_EXTRA_CONN_ALWAYS: the first media playlist request goes over the open connection, the extra connection comes at the first reload
            m_f_plFirstDone = true;
            if (sameServer) f_pl = false;
        }
    }
    if (f_hls2 && m_f_useOther) f_pl = !f_pl; // failover: the other connection, open to the same server
    m_f_useOther = false;
    TCP_Client&       tcp = f_pl ? m_plClient : client;
    TCP_ClientSecure& tls = f_pl ? m_plClientSecure : clientsecure;
    ps_ptr<char>&     connHost = f_pl ? m_plHost : (m_policy.hlsExtraConnection != HLS_EXTRA_CONN_NEVER ? m_segHost : m_currentHost); // last request on this connection

    if (m_f_connectionClose) { // the server closes the connection of the last request
        if (m_f_lastRequestPl) {
            m_plClient.stop();
            m_plClientSecure.stop();
        } else {
            client.stop();
            clientsecure.stop();
        }
        m_f_connectionClose = false;
    }
    m_f_lastRequestPl = f_pl;

    if (!connHost.valid()) connHost.assign("");
    auto dismantledLastHost = dismantle_host(connHost.get());
    cur_hwoe = dismantledLastHost.hwoe;

    bool f_equal = true;
    if (hwoe == cur_hwoe && port == dismantledLastHost.port && m_f_ssl == dismantledLastHost.ssl) {
        f_equal = true;
    } else {
        f_equal = false;
    }
    // Classic playlist entries often leave a stale keep-alive socket; force a fresh connection for the resolved stream URL.
    if (m_playlistFormat != FORMAT_M3U8 && (m_dataMode == AUDIO_PLAYLISTINIT || m_dataMode == AUDIO_PLAYLISTDATA)) { f_equal = false; }

    rqh.assignf("GET {}/{}", proxyPrefix(rqh_host.c_get()), path);
    rqh.append(" HTTP/1.1\r\n");
    rqh.appendf("Host: {}\r\n", rqh_host);
    rqh.append("Icy-MetaData:1\r\n");
    rqh.append("Pragma: no-cache\r\n");
    rqh.append("Cache-Control: no-cache\r\n");
    appendPolicyHeaders(rqh, true);
    rqh.append("Accept-Encoding: identity;q=1,*;q=0\r\n");
    rqh.append("Connection: keep-alive\r\n\r\n");

    info(*this, Audio::evt_info, "next URL: \"{}\"", c_host.get());

    if (f_equal == false) {
        tcp.stop();
        tls.stop();
    }
    m_client = tcp.connected() ? static_cast<Network_Client*>(&tcp) : static_cast<Network_Client*>(&tls);

    if (!m_client->connected()) {
        if (m_f_ssl) {
            m_client = &tls;
            if (m_f_ssl && port == 80) port = 443;
        } else {
            m_client = &tcp;
        }
        if (f_equal) info(*this, Audio::evt_info, "The host has disconnected, reconnecting");

        if (!connectClient(hwoe.get(), port)) {
            if (f_hls2 && hlsFailover("connect")) return httpPrint(host);
            if (f_hls2 && (f_pl || m_plClient.connected() || m_plClientSecure.connected())) { // two connections in use: go on with one
                m_plClient.stop();                                                            // the playlist connection failed, or it may be what the server objects to; the segment connection stays
                m_plClientSecure.stop();
                m_plHost.reset();
                m_f_lastRequestPl = false;
                m_f_hlsOneConnection = true; // set before the retry, so that it cannot come here again
                info(*this, Audio::evt_info, "HLS: an extra connection is not possible, using one connection");
                return httpPrint(host);
            }
            AUDIO_LOG_ERROR("connection lost {}", c_host.c_get());
            stopSong();
            return false;
        }
    }
    connHost.clone_from(c_host);
    m_currentHost = c_host;
    if (m_client->print(rqh.get()) < 0 && f_hls2 && hlsFailover("send")) return httpPrint(host);

    if (extension.ends_with_icase(".mp3"))
        m_expectedCodec = CODEC_MP3;
    else if (extension.ends_with_icase(".aac"))
        m_expectedCodec = CODEC_AAC;
    else if (extension.ends_with_icase(".wav"))
        m_expectedCodec = CODEC_WAV;
    else if (extension.ends_with_icase(".m4a"))
        m_expectedCodec = CODEC_M4A;
    else if (extension.ends_with_icase(".flac"))
        m_expectedCodec = CODEC_FLAC;
    else if (extension.ends_with_icase(".m4s")) { // is MP4-Container
        stopSong();
        AUDIO_LOG_WARN("MP4-Container not supported");
        return false;
    } else
        m_expectedCodec = CODEC_NONE;

    if (extension.ends_with_icase(".asx"))
        m_expectedPlsFmt = FORMAT_ASX;
    else if (extension.ends_with_icase(".m3u"))
        m_expectedPlsFmt = FORMAT_M3U;
    else if (extension.contains(".m3u8"))
        m_expectedPlsFmt = FORMAT_M3U8;
    else if (extension.ends_with_icase(".pls"))
        m_expectedPlsFmt = FORMAT_PLS;
    else
        m_expectedPlsFmt = FORMAT_NONE;

    m_audioFileSize = 0;
    m_dataMode = HTTP_RESPONSE_HEADER; // Handle header
    m_streamType = ST_WEBSTREAM;
    m_f_chunked = false;
    m_f_contentGzip = false;
    AUDIO_LOG_DEBUG("playlistFormat {}, dataMode {}, streamType: {}", plsFmtStr[m_playlistFormat], dataModeStr[m_dataMode], streamTypeStr[m_streamType]);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::httpRange(uint32_t seek, uint32_t length) {

    if (!m_f_running) return false;

    uint16_t     port = 0;     // port number
    ps_ptr<char> c_host;       // copy of host
    ps_ptr<char> hwoe;         // host without extension
    ps_ptr<char> rqh_host;     // host in request header
    ps_ptr<char> extension;    // extension
    ps_ptr<char> query_string; // parameter
    ps_ptr<char> path;         // extension + '?' + parameter
    ps_ptr<char> rqh;          // request header
    ps_ptr<char> cur_hwoe;     // m_currenthost without extension
    ps_ptr<char> range;        // e.g. "Range: bytes=124-"

    c_host.clone_from(m_currentHost);
    c_host.trim();
    auto dismantledHost = dismantle_host(c_host.get());

    //  https://edge.live.mp3.mdn.newmedia.nacamar.net:8000/ps-charivariwb/livestream.mp3;?user=ps-charivariwb;&pwd=ps-charivariwb-------
    //      |   |                                     |    |                              |
    //      |   |                                     |    |                              |             (query string)
    //  ssl?|   |<-----host without extension-------->|port|<----- --extension----------->|<-first parameter->|<-second parameter->.......
    //                                                     |
    //                                                     |<-----------------------------path------------------------------------------->

    m_f_ssl = dismantledHost.ssl;
    port = dismantledHost.port;
    if (dismantledHost.hwoe.valid()) hwoe.clone_from(dismantledHost.hwoe);
    if (dismantledHost.rqh_host.valid()) rqh_host.clone_from(dismantledHost.rqh_host);
    if (dismantledHost.extension.valid()) extension.clone_from(dismantledHost.extension);
    if (dismantledHost.query_string.valid()) query_string.clone_from(dismantledHost.query_string);

    if (extension.valid()) path.assign(extension.get());
    if (query_string.valid()) {
        path.append("?");
        path.append(query_string.get());
    }
    if (!hwoe.valid()) hwoe.assign("");
    if (!extension.valid()) extension.assign("");
    if (!path.valid()) path.assign("");

    path = urlencode(path.get(), true);

    if (!m_currentHost.valid()) m_currentHost.assign("");
    auto dismantledLastHost = dismantle_host(m_currentHost.get());
    cur_hwoe.clone_from(dismantledLastHost.hwoe);

    if (length == UINT32_MAX)
        range.assignf("Range: bytes={}-\r\n", seek);
    else
        range.assignf("Range: bytes={}-{}\r\n", seek, seek + length);

    rqh.assignf("GET {}/{} HTTP/1.1\r\n", proxyPrefix(rqh_host.c_get()), path.get());
    rqh.appendf("Host: {}\r\n", rqh_host.get());
    rqh.append("Accept: */*\r\n");
    rqh.append("Accept-Encoding: identity;q=1,*;q=0\r\n");
    rqh.append("Cache-Control: no-cache\r\n");
    rqh.append("Connection: keep-alive\r\n");
    rqh.appendf(range.c_get());
    rqh.appendf("Referer: {}\r\n", m_currentHost.c_get());
    rqh.append("Sec-GPC: 1\r\n");
    rqh.append("User-Agent: VLC/3.0.21 LibVLC/3.0.21 AppleWebKit/537.36 (KHTML, like Gecko)\r\n\r\n");

    if (m_client->connected()) { m_client->stop(); }
    if (m_f_ssl) {
        m_client = &clientsecure;
        if (m_f_ssl && port == 80) port = 443;
    } else {
        m_client = &client;
    }

    if (!connectClient(hwoe.get(), port)) {
        AUDIO_LOG_ERROR("connection lost {}", c_host.c_get());
        stopSong();
        return false;
    }

    // AUDIO_LOG_INFO("rqh \n{}", rqh.get());

    m_client->print(rqh.c_get());
    // m_resumeFilePos = seek; // used in processWebFile()
    m_dataMode = HTTP_RANGE_HEADER;
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
#if HAS_ARDUINO_FS == 1
bool Audio::connecttoFS(fs::FS& fs, const char* path, int32_t fileStartTime) {
#else
bool Audio::connecttoFS(const char* base_path, const char* path, int32_t fileStartTime) {
#endif

    ps_ptr<char> c_path;
    ps_ptr<char> audioPath;
    bool         res = false;
    m_fileStartTime = fileStartTime;
    m_codec = CODEC_NONE;

    if (!path) {
        AUDIO_LOG_ERROR("file path is not set");
        goto exit;
    } // guard
    c_path.copy_from(path); // copy from path
    c_path.trim();
    if (!c_path.contains(".")) {
        AUDIO_LOG_ERROR("No file extension found");
        goto exit;
    } // guard
    setDefaults(); // free buffers an set defaults

    if (c_path.ends_with_icase(".mp3")) m_codec = CODEC_MP3;
    if (c_path.ends_with_icase(".m4a")) m_codec = CODEC_M4A;
    if (c_path.ends_with_icase(".aac")) m_codec = CODEC_AAC;
    if (c_path.ends_with_icase(".wav")) m_codec = CODEC_WAV;
    if (c_path.ends_with_icase(".flac")) m_codec = CODEC_FLAC;
    if (c_path.ends_with_icase(".opus")) m_codec = CODEC_OGG;
    if (c_path.ends_with_icase(".ogg")) m_codec = CODEC_OGG;
    if (c_path.ends_with_icase(".oga")) m_codec = CODEC_OGG;

    if (m_codec == CODEC_OGG) m_f_ogg = true;
    if (m_codec == CODEC_NONE) { // guard
        int dotPos = c_path.last_index_of('.');
        AUDIO_LOG_WARN("The {} format is not supported", path + dotPos);
        goto exit;
    }

    if (!c_path.starts_with("/")) c_path.insert("/", 0);

#if HAS_ARDUINO_FS == 1
    if (!fs.exists(c_path.get())) {
        AUDIO_LOG_WARN("file not found: {}", c_path.get());
        goto exit;
    }
    info(*this, Audio::evt_info, "Reading file: \"{}\"", c_path.get());
    m_audiofile = fs.open(c_path.get());
#else
    if (!m_audiofile.open(base_path, c_path.c_get())) {
        AUDIO_LOG_WARN("file not found: {}", c_path.get());
        goto exit;
    } else {
        info(*this, Audio::evt_info, "Reading file: \"{}\"", c_path.get());
    }
#endif
    m_dataMode = AUDIO_LOCALFILE;
    m_audioFileSize = m_audiofile.size();
    m_f_running = true;
    res = true;

exit:
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::connecttospeech(const char* speech, const char* lang) {

    setDefaults();
    char host[] = "translate.google.com.vn";
    char path[] = "/translate_tts";

    m_speechtxt.assign(speech);             // unique pointer takes care of the memory management
    auto urlStr = urlencode(speech, false); // percent encoding

    ps_ptr<char> req; // request header
    req.assign("GET ");
    req.append(path);
    req.append("?ie=UTF-8&tl=");
    req.append(lang);
    req.append("&client=tw-ob&q=");
    req.append(urlStr.get());
    req.append(" HTTP/1.1\r\n");
    req.append("Host: ");
    req.append(host);
    req.append("\r\n");
    req.append("User-Agent: Mozilla/5.0 \r\n");
    req.append("Accept-Encoding: identity\r\n");
    req.append("Accept: text/html\r\n");
    req.append("Connection: close\r\n\r\n");

    m_client = &client;
    info(*this, Audio::evt_info, "connect to \"{}\"", host);
    if (!m_client->connect(host, 80, m_timeout_ms)) {
        AUDIO_LOG_ERROR("Connection failed");
        return false;
    }
    m_client->print(req.get());

    m_f_running = true;
    m_f_ssl = false;
    m_f_tts = true;
    m_dataMode = HTTP_RESPONSE_HEADER;
    m_lastHost.assign(host);
    m_currentHost.copy_from(host);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::showID3Tag(const char* tag, const char* value) {
    ps_ptr<char> id3tag;
    id3tag.set_name("id3tag");
    // V2.2
    if (!strcmp(tag, "CNT")) id3tag.assignf("Play counter: {}", value);
    if (!strcmp(tag, "COM")) id3tag.assignf("Comments: {}", value);
    if (!strcmp(tag, "CRA")) id3tag.assignf("Audio encryption: {}", value);
    if (!strcmp(tag, "CRM")) id3tag.assignf("Encrypted meta frame: {}", value);
    if (!strcmp(tag, "ETC")) id3tag.assignf("Event timing codes: {}", value);
    if (!strcmp(tag, "EQU")) id3tag.assignf("Equalization: {}", value);
    if (!strcmp(tag, "IPL")) id3tag.assignf("Involved people list: {}", value);
    if (!strcmp(tag, "PIC")) id3tag.assignf("Attached picture: {}", value);
    if (!strcmp(tag, "SLT")) id3tag.assignf("Synchronized lyric/text: {}", value);
    if (!strcmp(tag, "TAL")) id3tag.assignf("Album/Movie/Show title: {}", value);
    if (!strcmp(tag, "TBP")) id3tag.assignf("BPM (Beats Per Minute): {}", value);
    if (!strcmp(tag, "TCM")) id3tag.assignf("Composer: {}", value);
    if (!strcmp(tag, "TCO")) id3tag.assignf("Content type: {}", value);
    if (!strcmp(tag, "TCR")) id3tag.assignf("Copyright message: {}", value);
    if (!strcmp(tag, "TDA")) id3tag.assignf("Date: {}", value);
    if (!strcmp(tag, "TDY")) id3tag.assignf("Playlist delay: {}", value);
    if (!strcmp(tag, "TEN")) id3tag.assignf("Encoded by: {}", value);
    if (!strcmp(tag, "TFT")) id3tag.assignf("File type: {}", value);
    if (!strcmp(tag, "TIM")) id3tag.assignf("Time: {}", value);
    if (!strcmp(tag, "TKE")) id3tag.assignf("Initial key: {}", value);
    if (!strcmp(tag, "TLA")) id3tag.assignf("Language(s): {}", value);
    if (!strcmp(tag, "TLE")) id3tag.assignf("Length: {}", value);
    if (!strcmp(tag, "TMT")) id3tag.assignf("Media type: {}", value);
    if (!strcmp(tag, "TOA")) id3tag.assignf("Original artist(s)/performer(s): {}", value);
    if (!strcmp(tag, "TOF")) id3tag.assignf("Original filename: {}", value);
    if (!strcmp(tag, "TOL")) id3tag.assignf("Original Lyricist(s)/text writer(s): {}", value);
    if (!strcmp(tag, "TOR")) id3tag.assignf("Original release year: {}", value);
    if (!strcmp(tag, "TOT")) id3tag.assignf("Original album/Movie/Show title: {}", value);
    if (!strcmp(tag, "TP1")) id3tag.assignf("Lead artist(s)/Lead performer(s)/Soloist(s)/Performing group: {}", value);
    if (!strcmp(tag, "TP2")) id3tag.assignf("Band/Orchestra/Accompaniment: {}", value);
    if (!strcmp(tag, "TP3")) id3tag.assignf("Conductor/Performer refinement: {}", value);
    if (!strcmp(tag, "TP4")) id3tag.assignf("Interpreted, remixed, or otherwise modified by: {}", value);
    if (!strcmp(tag, "TPA")) id3tag.assignf("Part of a set: {}", value);
    if (!strcmp(tag, "TPB")) id3tag.assignf("Publisher: {}", value);
    if (!strcmp(tag, "TRC")) id3tag.assignf("ISRC (International Standard Recording Code): {}", value);
    if (!strcmp(tag, "TRD")) id3tag.assignf("Recording dates: {}", value);
    if (!strcmp(tag, "TRK")) id3tag.assignf("Track number/Position in set: {}", value);
    if (!strcmp(tag, "TSI")) id3tag.assignf("Size: {}", value);
    if (!strcmp(tag, "TSS")) id3tag.assignf("Software/hardware and settings used for encoding: {}", value);
    if (!strcmp(tag, "TT1")) id3tag.assignf("Content group description: {}", value);
    if (!strcmp(tag, "TT2")) id3tag.assignf("Title/Songname/Content description: {}", value);
    if (!strcmp(tag, "TT3")) id3tag.assignf("Subtitle/Description refinement: {}", value);
    if (!strcmp(tag, "TXT")) id3tag.assignf("Lyricist/text writer: {}", value);
    if (!strcmp(tag, "TXX")) id3tag.assignf("User defined text information frame: {}", value);
    if (!strcmp(tag, "TYE")) id3tag.assignf("Year: {}", value);
    if (!strcmp(tag, "UFI")) id3tag.assignf("Unique file identifier: {}", value);
    if (!strcmp(tag, "ULT")) id3tag.assignf("Unsychronized lyric/text transcription: {}", value);
    if (!strcmp(tag, "WAF")) id3tag.assignf("Official audio file webpage: {}", value);
    if (!strcmp(tag, "WAR")) id3tag.assignf("Official artist/performer webpage: {}", value);
    if (!strcmp(tag, "WAS")) id3tag.assignf("Official audio source webpage: {}", value);
    if (!strcmp(tag, "WCM")) id3tag.assignf("Commercial information: {}", value);
    if (!strcmp(tag, "WCP")) id3tag.assignf("Copyright/Legal information: {}", value);
    if (!strcmp(tag, "WPB")) id3tag.assignf("Publishers official webpage: {}", value);
    if (!strcmp(tag, "WXX")) id3tag.assignf("User defined URL link frame: {}", value);

    // V2.3 V2.4 tags
    if (!strcmp(tag, "COMM")) id3tag.assignf("Comment: {}", value);
    if (!strcmp(tag, "OWNE")) id3tag.assignf("Ownership: {}", value);
    if (!strcmp(tag, "PRIV")) id3tag.assignf("Private: {}", value);
    if (!strcmp(tag, "SYLT")) id3tag.assignf("SynLyrics: {}", value);
    if (!strcmp(tag, "TALB")) id3tag.assignf("Album: {}", value);
    if (!strcmp(tag, "TBPM")) id3tag.assignf("BeatsPerMinute: {}", value);
    if (!strcmp(tag, "TCAT")) id3tag.assignf("PodcastCategory: {}", value);
    if (!strcmp(tag, "TCMP")) id3tag.assignf("Compilation: {}", value);
    if (!strcmp(tag, "TCOM")) id3tag.assignf("Composer: {}", value);
    if (!strcmp(tag, "TCON")) id3tag.assignf("ContentType: {}", value);
    if (!strcmp(tag, "TCOP")) id3tag.assignf("Copyright: {}", value);
    if (!strcmp(tag, "TDAT")) id3tag.assignf("Date: {}", value);
    if (!strcmp(tag, "TDES")) id3tag.assignf("PodcastDescription: {}", value);
    if (!strcmp(tag, "TDOR")) id3tag.assignf("Original Release Year: {}", value);
    if (!strcmp(tag, "TDRC")) id3tag.assignf("Publication date: {}", value);
    if (!strcmp(tag, "TDRL")) id3tag.assignf("ReleaseTime: {}", value);
    if (!strcmp(tag, "TENC")) id3tag.assignf("Encoded by: {}", value);
    if (!strcmp(tag, "TEXT")) {} // id3tag.assignf("Lyricist: {}", value);
    if (!strcmp(tag, "TGID")) id3tag.assignf("PodcastID: {}", value);
    if (!strcmp(tag, "TIME")) id3tag.assignf("Time: {}", value);
    if (!strcmp(tag, "TIT1")) id3tag.assignf("Grouping: {}", value);
    if (!strcmp(tag, "TIT2")) id3tag.assignf("Title: {}", value);
    if (!strcmp(tag, "TIT3")) id3tag.assignf("Subtitle: {}", value);
    if (!strcmp(tag, "TLAN")) id3tag.assignf("Language: {}", value);
    if (!strcmp(tag, "TLEN")) id3tag.assignf("Length (ms): {}", value);
    if (!strcmp(tag, "TMED")) id3tag.assignf("Media: {}", value);
    if (!strcmp(tag, "TOAL")) id3tag.assignf("OriginalAlbum: {}", value);
    if (!strcmp(tag, "TOPE")) id3tag.assignf("OriginalArtist: {}", value);
    if (!strcmp(tag, "TOLY")) id3tag.assignf("OriginalLyricist: {}", value);
    if (!strcmp(tag, "TORY")) id3tag.assignf("OriginalReleaseYear: {}", value);
    if (!strcmp(tag, "TPE1")) id3tag.assignf("Artist: {}", value);
    if (!strcmp(tag, "TPE2")) id3tag.assignf("Band: {}", value);
    if (!strcmp(tag, "TPE3")) id3tag.assignf("Conductor: {}", value);
    if (!strcmp(tag, "TPE4")) id3tag.assignf("InterpretedBy: {}", value);
    if (!strcmp(tag, "TPOS")) id3tag.assignf("PartOfSet: {}", value);
    if (!strcmp(tag, "TPUB")) id3tag.assignf("Publisher: {}", value);
    if (!strcmp(tag, "TRCK")) id3tag.assignf("Track: {}", value);
    if (!strcmp(tag, "TRSN")) id3tag.assignf("InternetRadioStationName: {}", value);
    if (!strcmp(tag, "TSSE")) id3tag.assignf("SettingsForEncoding: {}", value);
    if (!strcmp(tag, "TRDA")) id3tag.assignf("RecordingDates: {}", value);
    if (!strcmp(tag, "TSO2")) id3tag.assignf("AlbumArtistSortOrder: {}", value);
    if (!strcmp(tag, "TSOA")) id3tag.assignf("AlbumSortOrder: {}", value);
    if (!strcmp(tag, "TSOP")) id3tag.assignf("PerformerSortOrder: {}", value);
    if (!strcmp(tag, "TSOC")) id3tag.assignf("ComposerSortOrder: {}", value);
    if (!strcmp(tag, "TSOT")) id3tag.assignf("TitleSortOrder: {}", value);
    if (!strcmp(tag, "TXXX")) id3tag.assignf("UserDefinedText: {}", value);
    if (!strcmp(tag, "TYER")) id3tag.assignf("Year: {}", value);
    if (!strcmp(tag, "USER")) id3tag.assignf("TermsOfUse: {}", value);
    if (!strcmp(tag, "USLT")) id3tag.assignf("Lyrics: {}", value);
    if (!strcmp(tag, "WCOM")) id3tag.assignf("Commercial URL: {}", value);
    if (!strcmp(tag, "WFED")) id3tag.assignf("Podcast URL: {}", value);
    if (!strcmp(tag, "WOAF")) id3tag.assignf("File URL: {}", value);
    if (!strcmp(tag, "WOAR")) id3tag.assignf("OfficialArtistWebpage: {}", value);
    if (!strcmp(tag, "WOAS")) id3tag.assignf("Source URL: {}", value);
    if (!strcmp(tag, "WORS")) id3tag.assignf("InternetRadioStationURL: {}", value);
    if (!strcmp(tag, "WXXX")) id3tag.assignf("User defined URL link frame: {}", value);
    if (!strcmp(tag, "XDOR")) id3tag.assignf("OriginalReleaseTime: {}", value);

    if (!id3tag.valid()) {
        AUDIO_LOG_DEBUG("unknown tag: {}", tag);
        return;
    }

    latinToUTF8(id3tag);

    if (id3tag.contains("?xml")) {
        showstreamtitle(id3tag.get());
        return;
    }

    if (id3tag.starts_with("Grouping")) {
        showstreamtitle(id3tag.get());
        return;
    }
    if (id3tag.strlen()) { info(*this, Audio::evt_id3data, "{}", id3tag.get()); }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::latinToUTF8(ps_ptr<char>& buff, bool UTF8check) {
    // most stations send  strings in UTF-8 but a few sends in latin. To standardize this, all latin strings are
    // converted to UTF-8. If UTF-8 is already present, nothing is done and true is returned.
    // A conversion to UTF-8 extends the string. Therefore it is necessary to know the buffer size. If the converted
    // string does not fit into the buffer, false is returned

    uint16_t pos = 0;
    uint16_t in = 0;
    uint16_t out = 0;
    bool     isUTF8 = true;

    // We cannot detect if a given string (or byte sequence) is a UTF-8 encoded text as for example each and every series
    // of UTF-8 octets is also a valid (if nonsensical) series of Latin-1 (or some other encoding) octets.
    // However not every series of valid Latin-1 octets are valid UTF-8 series. So you can rule out strings that do not conform
    // to the UTF-8 encoding schema:

    if (UTF8check) {
        const size_t strLen = buff.strlen();
        while (pos < strLen) {
            if ((uint8_t)buff[pos] <= 0x7F) { // 0xxxxxxx: ASCII
                pos++;
            } else if ((buff[pos] & 0xE0) == 0xC0) {
                // 110xxxxx 10xxxxxx: 2-byte
                if (pos + 1 >= strLen || (uint8_t)buff[pos] < 0xC2 || ((uint8_t)buff[pos + 1] & 0xC0) != 0x80) {
                    isUTF8 = false;
                    break;
                }
                pos += 2;
            } else if ((buff[pos] & 0xF0) == 0xE0) {
                // 1110xxxx 10xxxxxx 10xxxxxx: 3-byte
                if (pos + 2 >= strLen || ((uint8_t)buff[pos + 1] & 0xC0) != 0x80 || ((uint8_t)buff[pos + 2] & 0xC0) != 0x80) {
                    isUTF8 = false;
                    break;
                }
                if ((uint8_t)buff[pos] == 0xE0 && (uint8_t)buff[pos + 1] < 0xA0) {
                    isUTF8 = false;
                    break;
                } // Overlong
                if ((uint8_t)buff[pos] == 0xED && (uint8_t)buff[pos + 1] >= 0xA0) {
                    isUTF8 = false;
                    break;
                } // UTF-16 surrogate
                pos += 3;
            } else if ((buff[pos] & 0xF8) == 0xF0) {
                // 11110xxx 10xxxxxx 10xxxxxx 10xxxxxx: 4-byte
                if (pos + 3 >= strLen || ((uint8_t)buff[pos + 1] & 0xC0) != 0x80 || ((uint8_t)buff[pos + 2] & 0xC0) != 0x80 || ((uint8_t)buff[pos + 3] & 0xC0) != 0x80) {
                    isUTF8 = false;
                    break;
                }
                if ((uint8_t)buff[pos] == 0xF0 && (uint8_t)buff[pos + 1] < 0x90) {
                    isUTF8 = false;
                    break;
                } // Overlong
                if ((uint8_t)buff[pos] > 0xF4 || ((uint8_t)buff[pos] == 0xF4 && (uint8_t)buff[pos + 1] > 0x8F)) {
                    isUTF8 = false;
                    break;
                } // > U+10FFFF
                pos += 4;
            } else {
                isUTF8 = false;
                break; // Invalid first byte (continuation byte or 0xF8-0xFF)
            }
        }
        if (isUTF8) return; // is UTF-8, do nothing
    }
    ps_ptr<char> iso8859_1;
    iso8859_1.assign(buff.get());

    // Worst-case: all chars are latin1 > 0x7F became 2 Bytes → max length is twice +1
    std::size_t requiredSize = strlen(iso8859_1.get()) * 2 + 1;

    if (buff.size() < requiredSize) {
        buff.realloc(requiredSize);
        if (buff.size() < requiredSize) {
            AUDIO_LOG_ERROR("latinToUTF8: realloc failed (need {} bytes, have {})", requiredSize, buff.size());
            return; // keep original string, avoid buffer overflow
        }
    }

    // coding into UTF-8
    while (iso8859_1[in] != '\0') {
        if (iso8859_1[in] < 0x80) {
            buff[out++] = iso8859_1[in++];
        } else {
            buff[out++] = (0xC0 | (iso8859_1[in] >> 6));
            buff[out++] = (0x80 | (iso8859_1[in] & 0x3F));
            in++;
        }
    }
    buff[out] = '\0';
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::htmlToUTF8(char* str) { // convert HTML to UTF-8

    typedef struct { // --- EntityMap Definition ---
        const char* name;
        uint32_t    codepoint;
    } EntityMap;

    const EntityMap entities[] = {
        {"amp", 0x0026},    // &
        {"lt", 0x003C},     // <
        {"gt", 0x003E},     // >
        {"quot", 0x0022},   // "
        {"apos", 0x0027},   // '
        {"nbsp", 0x00A0},   // non-breaking space
        {"euro", 0x20AC},   // €
        {"copy", 0x00A9},   // ©
        {"reg", 0x00AE},    // ®
        {"trade", 0x2122},  // ™
        {"hellip", 0x2026}, // …
        {"ndash", 0x2013},  // –
        {"mdash", 0x2014},  // —
        {"sect", 0x00A7},   // §
        {"para", 0x00B6}    // ¶
    };

    // --- EntityMap Lookup ---
    auto find_entity = [&](const char* p, uint32_t* codepoint, int* entity_len) {
        for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]); i++) {
            const char* name = entities[i].name;
            size_t      len = strlen(name);
            if (strncmp(p + 1, name, len) == 0 && p[len + 1] == ';') {
                *codepoint = entities[i].codepoint;
                *entity_len = (int)(len + 2); // &name;
                return 1;
            }
        }
        return 0;
    };

    auto codepoint_to_utf8 = [&](uint32_t cp, char* dst) { // Convert a Codepoint (Unicode) to UTF-8, writes in DST, there is number of bytes back
        if (cp <= 0x7F) {
            dst[0] = cp;
            return 1;
        } else if (cp <= 0x7FF) {
            dst[0] = 0xC0 | (cp >> 6);
            dst[1] = 0x80 | (cp & 0x3F);
            return 2;
        } else if (cp <= 0xFFFF) {
            dst[0] = 0xE0 | (cp >> 12);
            dst[1] = 0x80 | ((cp >> 6) & 0x3F);
            dst[2] = 0x80 | (cp & 0x3F);
            return 3;
        } else if (cp <= 0x10FFFF) {
            dst[0] = 0xF0 | (cp >> 18);
            dst[1] = 0x80 | ((cp >> 12) & 0x3F);
            dst[2] = 0x80 | ((cp >> 6) & 0x3F);
            dst[3] = 0x80 | (cp & 0x3F);
            return 4;
        }
        return -1; // invalid Codepoint
    };

    char* p = str;
    while (*p != '\0') {
        if (p[0] == '&') {
            uint32_t cp;
            int      consumed;
            if (find_entity(p, &cp, &consumed)) { // looking for entity, such as &copy;
                char utf8[5] = {0};
                int  len = codepoint_to_utf8(cp, utf8);
                if (len > 0) {
                    size_t tail_len = strlen(p + consumed);
                    memmove(p + len, p + consumed, tail_len + 1);
                    memcpy(p, utf8, len);
                    p += len;
                    continue;
                }
            }
        }
        if (p[0] == '&' && p[1] == '#') {
            char*    endptr;
            uint32_t codepoint = strtol(p + 2, &endptr, 10);

            if (*endptr == ';' && codepoint <= 0x10FFFF) {
                char utf8[5] = {0};
                int  utf8_len = codepoint_to_utf8(codepoint, utf8);
                if (utf8_len > 0) {
                    //    size_t entity_len = endptr - p + 1;
                    size_t tail_len = strlen(endptr + 1);

                    // Show residual ring to the left
                    memmove(p + utf8_len, endptr + 1, tail_len + 1); // +1 because of '\0'

                    // Copy UTF-8 characters
                    memcpy(p, utf8, utf8_len);

                    // weiter bei neuem Zeichen
                    p += utf8_len;
                    continue;
                }
            }
        }
        p++;
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
size_t Audio::readAudioHeader(uint32_t bytes) {
    size_t bytesReaded = 0;
    if (m_codec == CODEC_WAV) {
        int res = read_WAV_Header(InBuff.getReadPtr(), bytes);
        if (res >= 0)
            bytesReaded = res;
        else { // error, skip header
            m_controlCounter = 100;
        }
    }
    if (m_codec == CODEC_MP3) {
        int res = read_ID3_Header(InBuff.getReadPtr(), bytes);
        if (res > 0 || m_controlCounter < 100)
            bytesReaded = res;
        else { // error, skip header
            m_controlCounter = 100;
        }
    }
    if (m_codec == CODEC_M4A) {
        int res = read_M4A_Header(InBuff.getReadPtr(), bytes);
        if (res >= 0)
            bytesReaded = res;
        else { // error, skip header
            m_controlCounter = 100;
        }
    }
    if (m_codec == CODEC_AAC) {
        // stream only, no header
        m_audioDataSize = m_audioFileSize;
        m_controlCounter = 100;
    }
    if (m_codec == CODEC_FLAC) {
        int res = read_FLAC_Header(InBuff.getReadPtr(), bytes);
        if (res >= 0)
            bytesReaded = res;
        else { // error
            stopSong();
        }
    }
    if (m_codec == CODEC_OPUS) { m_controlCounter = 100; }
    if (m_codec == CODEC_VORBIS) { m_controlCounter = 100; }
    if (m_codec == CODEC_OGG) { m_controlCounter = 100; }
    if (!isRunning()) {
        AUDIO_LOG_ERROR("Processing stopped due to invalid audio header");
        return 0;
    }
    return bytesReaded;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::read_WAV_Header(uint8_t* data, size_t len) {

    if (m_controlCounter == 0) {
        m_rwh.cs = 0;
        m_rwh.bts = 0;
        m_controlCounter++;
        if ((*data != 'R') || (*(data + 1) != 'I') || (*(data + 2) != 'F') || (*(data + 3) != 'F')) {
            AUDIO_LOG_ERROR("file has no RIFF tag");
            m_rwh.headerSize = 0;
            return -1; // false;
        } else {
            m_rwh.headerSize = 4;
            return 4; // ok
        }
    }

    if (m_controlCounter == 1) {
        m_controlCounter++;
        m_rwh.cs = (uint32_t)(*data + (*(data + 1) << 8) + (*(data + 2) << 16) + (*(data + 3) << 24) - 8);
        m_rwh.headerSize += 4;
        return 4; // ok
    }

    if (m_controlCounter == 2) {
        m_controlCounter++;
        if ((*data != 'W') || (*(data + 1) != 'A') || (*(data + 2) != 'V') || (*(data + 3) != 'E')) {
            AUDIO_LOG_ERROR("format tag is not WAVE");
            return -1; // false;
        } else {
            m_rwh.headerSize += 4;
            return 4;
        }
    }

    if (m_controlCounter == 3) {
        if ((*data == 'f') && (*(data + 1) == 'm') && (*(data + 2) == 't')) {
            m_controlCounter++;
            m_rwh.headerSize += 4;
            return 4;
        } else {
            m_rwh.headerSize += 4;
            return 4;
        }
    }

    if (m_controlCounter == 4) {
        m_controlCounter++;
        m_rwh.cs = (uint32_t)(*data + (*(data + 1) << 8));
        if (m_rwh.cs > 40) return -1; // false, something going wrong
        m_rwh.bts = m_rwh.cs - 16;    // bytes to skip if fmt chunk is >16
        m_rwh.headerSize += 4;
        return 4;
    }

    if (m_controlCounter == 5) {
        m_controlCounter++;
        uint16_t fc = (uint16_t)(*(data + 0) + (*(data + 1) << 8));                                               // Format code
        uint16_t ch = (uint16_t)(*(data + 2) + (*(data + 3) << 8));                                               // Number of interleaved channels
        uint32_t sr = (uint32_t)(*(data + 4) + (*(data + 5) << 8) + (*(data + 6) << 16) + (*(data + 7) << 24));   // Samplerate
        uint32_t dr = (uint32_t)(*(data + 8) + (*(data + 9) << 8) + (*(data + 10) << 16) + (*(data + 11) << 24)); // Datarate
        uint16_t dbs = (uint16_t)(*(data + 12) + (*(data + 13) << 8));                                            // Data block size
        uint16_t bps = (uint16_t)(*(data + 14) + (*(data + 15) << 8));                                            // Bits per sample

        m_rwh.channels = ch;
        m_rwh.sampleRate = sr;
        m_rwh.bitsPerSample = bps;

        info(*this, Audio::evt_info, "FormatCode: {}", fc);
        // info(*this, Audio::evt_info, "Channel: {}", nic);
        // info(*this, Audio::evt_info, "SampleRate (Hz): {}", sr);
        info(*this, Audio::evt_info, "DataRate: {}", dr);
        info(*this, Audio::evt_info, "DataBlockSize: {}", dbs);

        if ((bps != 8) && (bps != 16) && (bps != 24) && (bps != 32)) {
            info(*this, Audio::evt_info, "BitsPerSample is {},  must be 8, 16, 24 or 32", bps);
            stopSong();
            return -1;
        }
        if ((ch != 1) && (ch != 2)) {
            info(*this, Audio::evt_info, "num channels is {},  must be 1 or 2", ch);
            stopSong();
            return -1;
        }
        if (fc != 1) {
            AUDIO_LOG_ERROR("format code is not 1 (PCM)");
            stopSong();
            return -1; // false;
        }
        m_decoder->setRawBlockParams(ch, sr, bps, 0, 0);
        m_nominal_bitrate = ch * sr * bps;
        m_rwh.headerSize += 16;
        return 16; // ok
    }

    if (m_controlCounter == 6) {
        m_controlCounter++;
        m_rwh.headerSize += m_rwh.bts;
        return m_rwh.bts; // skip to data
    }

    if (m_controlCounter == 7) {
        if ((*(data + 0) == 'd') && (*(data + 1) == 'a') && (*(data + 2) == 't') && (*(data + 3) == 'a')) {
            m_controlCounter++;
            //    vTaskDelay(30 / portTICK_PERIOD_MS);
            m_rwh.headerSize += 4;
            return 4;
        } else {
            m_rwh.headerSize++;
            return 1;
        }
    }

    if (m_controlCounter == 8) {
        m_controlCounter++;
        size_t cs = *(data + 0) + (*(data + 1) << 8) + (*(data + 2) << 16) + (*(data + 3) << 24); // read chunkSize
        m_rwh.headerSize += 4;
        if (cs) {
            m_audioDataSize = cs - 44;
        } else { // sometimes there is nothing here
            m_audioDataSize = m_audioFileSize - m_rwh.headerSize;
        }

        m_audio_file_duration = m_audioDataSize / (m_rwh.sampleRate * m_rwh.channels);
        if (m_rwh.bitsPerSample == 16) m_audio_file_duration /= 2;
        if (m_rwh.bitsPerSample == 32) m_audio_file_duration /= 4;
        return 4;
    }
    m_controlCounter = 100; // header succesfully read
    m_audioDataStart = m_rwh.headerSize;
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::read_FLAC_Header(uint8_t* data, size_t len) {

    if (m_controlCounter != FLAC_BEGIN && m_rflh.retvalue) {
        if (m_rflh.retvalue > len) { // if returnvalue > bufferfillsize
            if (len > InBuff.getMaxBlockSize()) len = InBuff.getMaxBlockSize();
            m_rflh.retvalue -= len; // and wait for more bufferdata
            return len;
        } else {
            size_t tmp = m_rflh.retvalue;
            m_rflh.retvalue = 0;
            return tmp;
        }
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_BEGIN) { // init
        m_rflh.reset();
        m_controlCounter = FLAC_MAGIC;
        m_rflh.picVec.clear();
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_MAGIC) {            /* check MAGIC STRING */
        if (specialIndexOf(data, "OggS", 10) == 0) { // is ogg
            m_rflh.headerSize = 0;
            m_rflh.retvalue = 0;
            m_controlCounter = FLAC_OKAY;
            return 0;
        }
        if (specialIndexOf(data, "fLaC", 10) != 0) {
            if (specialIndexOf(data, "ID3", 10) == 0) { // has ID3 before fLaC
                // Synchsafe-Size
                uint32_t size = (data[6] << 21) | (data[7] << 14) | (data[8] << 7) | data[9];
                size += 10;             // header + body
                m_rflh.retvalue = size; // skip ID3 header + body
                return 0;
            }
            AUDIO_LOG_ERROR("Magic String 'fLaC' not found in header");
            stopSong();
            return -1;
        }

        m_controlCounter = FLAC_MBH; // METADATA_BLOCK_HEADER
        m_rflh.headerSize = 4;
        m_rflh.retvalue = 4;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_MBH) { /* METADATA_BLOCK_HEADER */
        uint8_t blockType = *data;

        if (!m_rflh.f_lastMetaBlock) {
            if ((blockType & 127) == 0) m_controlCounter = FLAC_SINFO;
            if ((blockType & 127) == 1) m_controlCounter = FLAC_PADDING;
            if ((blockType & 127) == 2) m_controlCounter = FLAC_APP;
            if ((blockType & 127) == 3) m_controlCounter = FLAC_SEEK;
            if ((blockType & 127) == 4) m_controlCounter = FLAC_VORBIS;
            if ((blockType & 127) == 5) m_controlCounter = FLAC_CUESHEET;
            if ((blockType & 127) == 6) m_controlCounter = FLAC_PICTURE;
            if ((blockType & 128)) { m_rflh.f_lastMetaBlock = true; }
            m_rflh.headerSize += 1;
            m_rflh.retvalue = 1;
            return 0;
        }

        m_controlCounter = FLAC_OKAY;

        m_audioDataStart = m_rflh.headerSize;
        m_audioDataSize = m_audioFileSize - m_audioDataStart;
        m_decoder->setRawBlockParams(m_rflh.numChannels, m_rflh.sampleRate, m_rflh.bitsPerSample, m_rflh.totalSamplesInStream, (uint32_t)m_audioDataSize);
        if (m_rflh.picLen) {
            size_t pos = m_audioDataStart;
            info(*this, Audio::evt_image, m_rflh.picVec);
        }

        if (m_rflh.duration) {
            m_rflh.nominalBitrate = (m_audioDataSize * 8) / m_rflh.duration;
            m_nominal_bitrate = m_rflh.nominalBitrate;
            m_audio_file_duration = m_rflh.duration;
        }
        m_rflh.retvalue = 0;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_SINFO) { /* Stream info block */
        size_t l = bigEndian(data, 3);
        vTaskDelay(2 / portTICK_PERIOD_MS);
        m_rflh.maxBlockSize = bigEndian(data + 5, 2);
        info(*this, Audio::evt_info, "FLAC maxBlockSize: {}", m_rflh.maxBlockSize);
        vTaskDelay(2 / portTICK_PERIOD_MS);
        m_rflh.maxFrameSize = bigEndian(data + 10, 3);
        if (m_rflh.maxFrameSize) {
            info(*this, Audio::evt_info, "FLAC maxFrameSize: {}", m_rflh.maxFrameSize);
        } else {
            info(*this, Audio::evt_info, "FLAC maxFrameSize: N/A");
        }
        if (m_rflh.maxFrameSize > InBuff.getMaxBlockSize()) {
            AUDIO_LOG_ERROR("FLAC maxFrameSize too large!");
            stopSong();
            return -1;
        }
        vTaskDelay(2 / portTICK_PERIOD_MS);
        uint32_t nextval = bigEndian(data + 13, 3);
        m_rflh.sampleRate = nextval >> 4;
        info(*this, Audio::evt_info, "FLAC sampleRate (Hz): {}", m_rflh.sampleRate);
        vTaskDelay(2 / portTICK_PERIOD_MS);
        m_rflh.numChannels = ((nextval & 0x06) >> 1) + 1;
        info(*this, Audio::evt_info, "FLAC numChannels: {}", m_rflh.numChannels);
        vTaskDelay(2 / portTICK_PERIOD_MS);
        uint8_t bps = (nextval & 0x01) << 4;
        bps += (*(data + 16) >> 4) + 1;
        m_rflh.bitsPerSample = bps;
        if ((bps != 8) && (bps != 16) && (bps != 24)) {
            AUDIO_LOG_ERROR("bits per sample must be 8, 16 or 24, is {}", bps);
            stopSong();
            return -1;
        }
        info(*this, Audio::evt_info, "FLAC bitsPerSample: {}", m_rflh.bitsPerSample);
        m_rflh.totalSamplesInStream = bigEndian(data + 17, 4);
        if (m_rflh.totalSamplesInStream) {
            // info(*this, Audio::evt_info, "total samples in stream: {}", m_rflh.totalSamplesInStream);
            m_total_samples_in_file = m_rflh.totalSamplesInStream;
        } else {
            // info(*this, Audio::evt_info, "total samples in stream: N/A");
        }
        if (bps != 0 && m_rflh.totalSamplesInStream && m_rflh.sampleRate) { m_rflh.duration = m_rflh.totalSamplesInStream / m_rflh.sampleRate; }
        m_controlCounter = FLAC_MBH; // METADATA_BLOCK_HEADER
        m_rflh.retvalue = l + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_PADDING) { /* PADDING */
        size_t l = bigEndian(data, 3);
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = l + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_APP) { /* APPLICATION */
        size_t l = bigEndian(data, 3);
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = l + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_SEEK) { /* SEEKTABLE */
        size_t l = bigEndian(data, 3);
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = l + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_VORBIS) { /* VORBIS COMMENT */ // field names

        auto parse_flac_timestamp = [&](const char* s) {
            if (!s || *s != '[') return -1;
            int mm = 0, ss = 0, hh = 0;
            if (sscanf(s, "[%d:%d.%d]", &mm, &ss, &hh) == 3) { return mm * 60000 + ss * 1000 + hh * 10; }
            return -1;
        };

        ps_ptr<char> vendorString;
        ps_ptr<char> commentString;
        ps_ptr<char> lyricsBuffer;
        size_t       vendorLength = bigEndian(data, 3);
        size_t       idx = 0;
        data += 3;
        idx += 3;
        size_t vendorStringLength = data[0] + (data[1] << 8) + (data[2] << 16) + (data[3] << 24);
        if (vendorStringLength) {
            data += 4;
            idx += 4;
        }
        if (vendorStringLength > 495) vendorStringLength = 495; // guard
        vendorString.assign((const char*)data, vendorStringLength);
        vendorString.insert("VENDOR_STRING: ", 0);
        info(*this, Audio::evt_id3data, "{}", vendorString.get());
        data += vendorStringLength;
        idx += vendorStringLength;
        size_t commentListLength = data[0] + (data[1] << 8) + (data[2] << 16) + (data[3] << 24);
        data += 4;
        idx += 4;

        for (int i = 0; i < commentListLength; i++) {
            (void)i;
            size_t commentLength = data[0] + (data[1] << 8) + (data[2] << 16) + (data[3] << 24);
            data += 4;
            idx += 4;
            if (commentLength) { // guard
                commentString.assign((const char*)data, commentLength);
                if (commentString.starts_with("LYRICS="))
                    lyricsBuffer.clone_from(commentString);
                else
                    info(*this, Audio::evt_id3data, "{}", commentString.get());
            }
            data += commentLength;
            idx += commentLength;
            if (idx > vendorLength + 3) { AUDIO_LOG_ERROR("VORBIS COMMENT section is too long"); }
        }
        ps_ptr<char> tmp;
        ps_ptr<char> timestamp;
        timestamp.alloc(12, "timestamp");
        if (lyricsBuffer.valid()) {
            lyricsBuffer.remove_prefix("LYRICS=");
            idx = 0;
            while (idx < lyricsBuffer.size()) {
                int pos = lyricsBuffer.index_of('\n', idx);
                if (pos == -1) break;
                int len = pos - idx + 1;
                tmp.copy_from(lyricsBuffer.get() + idx, len);
                idx += len;
                if (tmp.ends_with("\n")) tmp.truncate_at('\n');
                // tmp content e.g.: [00:27.07]Jetzt kommt die Zeit
                //                   [00:28.84]Auf die ihr euch freut
                timestamp.copy_from(tmp.get(), 10);

                int ms = parse_flac_timestamp(timestamp.c_get());

                // timestamp.remove_chars("[]:.");
                // timestamp.append("0"); // to ms 0028840
                tmp.remove_before(10, true);
                if (tmp.strlen() > 0) {
                    m_syltLines.push_back(std::move(tmp));
                    m_syltTimeStamp.push_back(ms);
                }
            }
            info(*this, Audio::evt_info, "audiofile contains synchronized lyrics");
            // for(int i = 0; i < m_syltLines.size(); i++){
            //     info(*this, evt_lyrics, "{:07} ms,   {}", m_syltTimeStamp[i], m_syltLines[i].c_get());
            // }
        }
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = vendorLength + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_CUESHEET) { /* CUESHEET */
        size_t l = bigEndian(data, 3);
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = l + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == FLAC_PICTURE) { /* PICTURE */
        m_rflh.picLen = bigEndian(data, 3);
        m_rflh.picPos = m_rflh.headerSize + 3;
        m_rflh.picVec.push_back(m_rflh.picPos);
        m_rflh.picVec.push_back(m_rflh.picLen);
        AUDIO_LOG_DEBUG("FLAC PICTURE, pos {}, size {}", m_rflh.picPos, m_rflh.picLen);
        m_controlCounter = FLAC_MBH;
        m_rflh.retvalue = m_rflh.picLen + 3;
        m_rflh.headerSize += m_rflh.retvalue;
        return 0;
    }
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

int Audio::read_ID3_Header(uint8_t* data, size_t len) {
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_BEGIN) { /* read ID3 tag and ID3 header size */
        m_controlCounter = MP3_ID3HEADER;
        m_ID3Hdr.reset(); // reset all
        m_ID3Hdr.iBuffSize = 4096;
        m_ID3Hdr.iBuff.alloc(m_ID3Hdr.iBuffSize + 10, "m_ID3Hdr.iBuff");
        memset(m_ID3Hdr.tag, 0, sizeof(m_ID3Hdr.tag));
        return 0;
    }
    if (m_controlCounter == MP3_NEXTID3) {
        m_controlCounter = MP3_ID3HEADER;
        // reset specific
        m_ID3Hdr.id3Size = 0;
        //    m_ID3Hdr.totalId3Size = 0; // if we have more header, id3_1_size + id3_2_size + ....
        m_ID3Hdr.remainingHeaderBytes = 0;
        m_ID3Hdr.v22_tag_length = 0;
        m_ID3Hdr.ID3version = 0;
        m_ID3Hdr.ehsz = 0;
        m_ID3Hdr.framesize = 0;
        m_ID3Hdr.compressed = false;
        m_ID3Hdr.SYLT.size = 0;
        m_ID3Hdr.SYLT.pos = 0;
        m_ID3Hdr.iBuffSize = 4096;
        m_ID3Hdr.iBuff.alloc(m_ID3Hdr.iBuffSize + 10, "m_ID3Hdr.iBuff");
        memset(m_ID3Hdr.tag, 0, sizeof(m_ID3Hdr.tag));
        return 0;
    }

    if (m_controlCounter == MP3_ID3HEADER) {
        m_controlCounter = MP3_EXTHEADER;
        int retval = 0;
        if (!m_f_m3u8data) info(*this, Audio::evt_info, "File-Size: {}", m_audioFileSize);

        m_ID3Hdr.remainingHeaderBytes = 0;
        m_ID3Hdr.ehsz = 0;
        if (specialIndexOf(data, "ID3", 4) != 0) { // ID3 not found
            if (!m_f_m3u8data) { info(*this, Audio::evt_info, "file has no ID3 tag, skip metadata"); }
            m_audioDataSize = m_audioFileSize;
            // if(!m_f_m3u8data) info(*this, Audio::evt_info, "Audio-Length: {}", m_audioDataSize);
            m_controlCounter = MP3_XING; // have xing?
            return 0;                    // error, no ID3 signature found
        }
        m_ID3Hdr.ID3version = *(data + 3);
        switch (m_ID3Hdr.ID3version) {
            case 2:
                m_f_unsync = (*(data + 5) & 0x80);
                m_f_exthdr = false;
                break;
            case 3:
            case 4:
                m_f_unsync = (*(data + 5) & 0x80); // bit7
                m_f_exthdr = (*(data + 5) & 0x40); // bit6 extended header
                break;
        };
        m_ID3Hdr.id3Size = bigEndian(data + 6, 4, 7); //  ID3v2 size  4 * %0xxxxxxx (shift left seven times!!)
        m_ID3Hdr.id3Size += 10;

        retval = 10;

        // Every read from now may be unsync'd
        if (!m_f_m3u8data) info(*this, Audio::evt_info, "ID3 framesSize: {}", m_ID3Hdr.id3Size);
        if (!m_f_m3u8data) info(*this, Audio::evt_info, "ID3 version: 2.{}", m_ID3Hdr.ID3version);

        if (m_ID3Hdr.ID3version == 2) { m_controlCounter = MP3_ID3V22; }
        m_ID3Hdr.remainingHeaderBytes = m_ID3Hdr.id3Size;
        m_ID3Size = m_ID3Hdr.id3Size;
        m_ID3Hdr.remainingHeaderBytes -= 10;

        if (m_f_exthdr) {
            m_ID3Hdr.ehsz = bigEndian(data + 10, 4, 7); // syncSave
            info(*this, Audio::evt_info, "ID3 extended header, size: {}", m_ID3Hdr.ehsz);
            m_ID3Hdr.ehsz -= 4;
            m_ID3Hdr.remainingHeaderBytes -= 4;
            m_ID3Hdr.id3Size += 4;
            retval += 4;
        }
        return retval;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_EXTHEADER) { // skip extended header if exists
        if (m_ID3Hdr.ehsz > len) {
            m_ID3Hdr.ehsz -= len;
            m_ID3Hdr.remainingHeaderBytes -= len;
            return len;
        } // Throw it away
        else {
            m_controlCounter = MP3_ID3FRAME;
            m_ID3Hdr.remainingHeaderBytes -= m_ID3Hdr.ehsz;
            return m_ID3Hdr.ehsz;
        } // Throw it away
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_ID3FRAME) { // read a ID3 frame, get the tag
        if (m_ID3Hdr.remainingHeaderBytes == 0) {
            m_controlCounter = MP3_XING;
            return 0;
        }
        m_controlCounter = MP3_FRAMESIZE;
        m_ID3Hdr.frameid[0] = *(data + 0);
        m_ID3Hdr.frameid[1] = *(data + 1);
        m_ID3Hdr.frameid[2] = *(data + 2);
        m_ID3Hdr.frameid[3] = *(data + 3);
        m_ID3Hdr.frameid[4] = 0;
        for (uint8_t i = 0; i < 4; i++) m_ID3Hdr.tag[i] = m_ID3Hdr.frameid[i]; // tag = frameid
        if (m_ID3Hdr.frameid[0] == 0 && m_ID3Hdr.frameid[1] == 0 && m_ID3Hdr.frameid[2] == 0 && m_ID3Hdr.frameid[3] == 0) {
            // We're in padding
            m_controlCounter = MP3_LASTFRAMES; // all ID3 metadata processed
        }
        m_ID3Hdr.remainingHeaderBytes -= 4;
        return 4;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_FRAMESIZE) { // get the frame size
        m_controlCounter = MP3_TAG;

        if (m_ID3Hdr.ID3version == 4) {
            m_ID3Hdr.framesize = bigEndian(data, 4, 7); // << 7
        } else {
            m_ID3Hdr.framesize = bigEndian(data, 4); // << 8
        }

        uint8_t frameFlag_0 = *(data + 4);
        uint8_t frameFlag_1 = *(data + 5);
        (void)frameFlag_0;
        m_ID3Hdr.compressed = frameFlag_1 & 0x80; // Frame is compressed using [#ZLIB zlib] with 4 bytes for 'decompressed
        uint32_t decompsize = 0;
        if (m_ID3Hdr.compressed) {
            // AUDIO_LOG_INFO("iscompressed");
            decompsize = bigEndian(data + 6, 4);
            (void)decompsize;
            // AUDIO_LOG_INFO("decompsize={}", decompsize);
            m_ID3Hdr.remainingHeaderBytes -= 6 + 4;
            return 6 + 4;
        }
        m_ID3Hdr.remainingHeaderBytes -= 6;
        return 6;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_SKIP) { // If the frame is larger than m_ID3Hdr.framesize, skip the rest
        if (m_ID3Hdr.framesize > len) {
            m_ID3Hdr.framesize -= len;
            m_ID3Hdr.remainingHeaderBytes -= len;
            return len;
        } else {
            m_controlCounter = MP3_ID3FRAME; // check next frame
            m_ID3Hdr.remainingHeaderBytes -= m_ID3Hdr.framesize;
            return m_ID3Hdr.framesize;
        }
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_TAG) { // Read the value
        m_controlCounter = MP3_SKIP;   // only read 256 bytes

        uint8_t textEncodingByte = *(data + 0); // ID3v2 Text-Encoding-Byte
        // $00 – ISO-8859-1 (LATIN-1, Identical to ASCII for values smaller than 0x80).
        // $01 – UCS-2 encoded Unicode with BOM (Byte Order Mark), in ID3v2.2 and ID3v2.3.
        // $02 – UTF-16BE encoded Unicode without BOM (Byte Order Mark) , in ID3v2.4.
        // $03 – UTF-8 encoded Unicode, in ID3v2.4.

        if (startsWith(m_ID3Hdr.tag, "APIC")) { // a image embedded in file, passing it to external function
            m_ID3Hdr.APIC_vec.push_back(m_ID3Hdr.totalId3Size + m_ID3Hdr.id3Size - m_ID3Hdr.remainingHeaderBytes);
            m_ID3Hdr.APIC_vec.push_back(m_ID3Hdr.framesize);
            AUDIO_LOG_DEBUG("APIC_pos {}, APIC_size {}", m_ID3Hdr.APIC_vec[2 * m_ID3Hdr.numID3Header], m_ID3Hdr.APIC_vec[2 * m_ID3Hdr.numID3Header + 1]);
            return 0;
        }

        if (startsWith(m_ID3Hdr.tag, "SYLT") || startsWith(m_ID3Hdr.tag, "USLT")) { // any lyrics embedded in file, passing it to external function
            m_controlCounter = MP3_SYLT;
            return 0;
        }

        if ( // proprietary not standard information
            startsWith(m_ID3Hdr.tag, "PRIV")) {
            ; // AUDIO_LOG_ERROR("PRIV");
            return 0;
        }
        if (startsWith(m_ID3Hdr.tag, "TSIZ") || startsWith(m_ID3Hdr.tag, "XTRA")) { // tag with invalid length, skip everything and find the first sync word
            m_ID3Hdr.framesize = 0;
            size_t tmp = m_ID3Hdr.remainingHeaderBytes;
            m_ID3Hdr.remainingHeaderBytes = 0;
            return tmp;
        }

        if (m_ID3Hdr.framesize == 0) return 0;

        ps_ptr<char> tmp;
        tmp.set_name("tmp");
        ps_ptr<char> content_descriptor;
        content_descriptor.set_name("content_descriptor");
        size_t   fs = m_ID3Hdr.framesize; // fs = size of the frame data field as read from header
        size_t   bytesToCopy = fs;
        size_t   textDataLength = 0;
        uint16_t idx = 0;

        if (bytesToCopy >= m_ID3Hdr.iBuffSize) { bytesToCopy = m_ID3Hdr.iBuffSize - 1; } // make sure a zero terminator fits
        if (bytesToCopy > 0) { textDataLength = bytesToCopy - 1; }                       // Only if there are data that we can shorten
        for (int i = 0; i < textDataLength; i++) {
            m_ID3Hdr.iBuff[i] = *(data + i + 1); // Skipped the first byte (Encoding)
        }

        if (textEncodingByte == 1 || textEncodingByte == 2) { // is UTF-16LE or UTF-16BE
            m_ID3Hdr.iBuff[textDataLength] = 0;               // UTF-16: set double zero terminator
            m_ID3Hdr.iBuff[textDataLength + 1] = 0;           // second '\0' for UTF-16
        } else {
            m_ID3Hdr.iBuff[textDataLength] = 0; // only one '\0' for ISO-8859-1 or UTF-8
        }

        m_ID3Hdr.framesize -= fs;

        uint16_t dataLength = fs - 1;
        bool     isBigEndian = (textEncodingByte == 2);

        char encodingTab[4][12] = {"ISO-8859-1", "UTF-16", "UTF-16BE", "UTF-8"};

        if (startsWith(m_ID3Hdr.tag, "COMM")) { // language code
            m_ID3Hdr.lang[0] = m_ID3Hdr.iBuff[0];
            m_ID3Hdr.lang[1] = m_ID3Hdr.iBuff[1];
            m_ID3Hdr.lang[2] = m_ID3Hdr.iBuff[2];
            m_ID3Hdr.lang[3] = '\0';

            idx = 4;
            if (textEncodingByte == 1 || textEncodingByte == 2) idx++;

            uint16_t cd_len = 0;
            if (textEncodingByte == 0)
                cd_len = 1 + content_descriptor.copy_from_iso8859_1(m_ID3Hdr.iBuff.get() + idx); // iso8859_1
            else if (textEncodingByte == 3)
                cd_len = 1 + content_descriptor.copy_from(m_ID3Hdr.iBuff.get() + idx); // utf-8
            else
                cd_len = 2 + content_descriptor.copy_from_utf16(m_ID3Hdr.iBuff.get() + idx, isBigEndian); // utf-16
            if (cd_len > 2) info(*this, Audio::evt_info, "Comment: text encoding; {}, language {}, content_descriptor: {}", encodingTab[textEncodingByte], m_ID3Hdr.lang, content_descriptor.c_get());

            idx += cd_len;
            // AUDIO_LOG_INFO("Tag: {}, Length: {}, Format: {}", m_ID3Hdr.tag, textDataLength, encodingTab[textEncodingByte]);
        } else {
            if (textEncodingByte == 0) {
                tmp.copy_from_iso8859_1(m_ID3Hdr.iBuff.get() + idx);
            } // ISO-8859-1
            else if (textEncodingByte == 1 || textEncodingByte == 2) {
                tmp.copy_from_utf16(m_ID3Hdr.iBuff.get() + idx, isBigEndian);
            } // UTF-16LE oder UTF-16BE
            else if (textEncodingByte == 3) {
                tmp.copy_from(m_ID3Hdr.iBuff.get() + idx);
            } // UTF-8 copy directly because no conversion is necessary
        }
        showID3Tag(m_ID3Hdr.tag, tmp.c_get());
        m_ID3Hdr.remainingHeaderBytes -= fs;
        return fs;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_SYLT) { // SYLT
        m_controlCounter = MP3_SKIP;
        if (m_dataMode == AUDIO_LOCALFILE || (m_streamType == ST_WEBFILE)) {
            ps_ptr<char> tmp;
            ps_ptr<char> content_descriptor;
            ps_ptr<char> syltBuff;
            bool         isBigEndian = true;
            int          idx = 0;
            m_ID3Hdr.SYLT.pos = m_ID3Hdr.id3Size - m_ID3Hdr.remainingHeaderBytes;
            m_ID3Hdr.SYLT.size = m_ID3Hdr.framesize;
            if (m_ID3Hdr.SYLT.size > len) return 0; // not enough data buffered yet, wait for more
            syltBuff.copy_from(data, m_ID3Hdr.SYLT.size);
            m_ID3Hdr.SYLT.text_encoding = syltBuff[0]; // 0=ISO-8859-1, 1=UTF-16, 2=UTF-16BE, 3=UTF-8
            if (m_ID3Hdr.SYLT.text_encoding == 1) isBigEndian = false;
            if (m_ID3Hdr.SYLT.text_encoding > 3) {
                AUDIO_LOG_ERROR("unknown text encoding: {}", m_ID3Hdr.SYLT.text_encoding);
                m_ID3Hdr.SYLT.text_encoding = 0;
            }
            char encodingTab[4][12] = {"ISO-8859-1", "UTF-16", "UTF-16BE", "UTF-8"};
            memcpy(m_ID3Hdr.SYLT.lang, syltBuff.get() + 1, 3);
            m_ID3Hdr.SYLT.lang[3] = '\0';
            info(*this, Audio::evt_info, "Lyrics: text_encoding: {}, language: {}, size {}", encodingTab[m_ID3Hdr.SYLT.text_encoding], m_ID3Hdr.SYLT.lang, m_ID3Hdr.SYLT.size);
            m_ID3Hdr.SYLT.time_stamp_format = syltBuff[4];
            m_ID3Hdr.SYLT.content_type = syltBuff[5];
            idx = 6;
            uint16_t cd_len = 0;
            if (m_ID3Hdr.SYLT.text_encoding == 0)
                cd_len = 1 + content_descriptor.copy_from_iso8859_1(syltBuff.get() + idx); // iso8859_1
            else if (m_ID3Hdr.SYLT.text_encoding == 3)
                cd_len = 1 + content_descriptor.copy_from(syltBuff.get() + idx); // utf-8
            else
                cd_len = 2 + content_descriptor.copy_from_utf16(syltBuff.get() + idx, isBigEndian); // utf-16
            if (cd_len > 2) info(*this, Audio::evt_info, "Lyrics: content_descriptor: {}", content_descriptor.c_get());

            idx += cd_len;
            while (idx < m_ID3Hdr.SYLT.size) {
                if (m_ID3Hdr.SYLT.text_encoding == 0)
                    idx += 1 + tmp.copy_from_iso8859_1(syltBuff.get() + idx); // ISO8859_1
                else if (m_ID3Hdr.SYLT.text_encoding == 3)
                    idx += 1 + tmp.copy_from(syltBuff.get() + idx); // UTF-8
                else
                    idx += 2 + tmp.copy_from_utf16(syltBuff.get() + idx, isBigEndian); // UTF-16LE, UTF-16BE

                if (idx + 4 <= m_ID3Hdr.SYLT.size) {
                    if (tmp.starts_with("\n")) { tmp.remove_before(1); }
                    uint32_t timestamp = bigEndian((uint8_t*)syltBuff.get() + idx, 4);
                    m_syltLines.push_back(std::move(tmp));
                    m_syltTimeStamp.push_back(timestamp);
                }
                idx += 4;
            }
            info(*this, Audio::evt_info, "audiofile contains synchronized lyrics");
            // for(int i = 0; i < m_syltLines.size(); i++){
            //     info(*this, evt_lyrics, "{:07} ms,   {}", m_syltTimeStamp[i], m_syltLines[i].c_get());
            // }
        }
        return 0;
    }

    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -

    // --- section V2.2 only , higher Vers above ----
    // see https://mutagen-specs.readthedocs.io/en/latest/id3/id3v2.2.html
    if (m_controlCounter == MP3_ID3V22) { // frames in V2.2, 3bytes identifier, 3bytes size descriptor

        if (m_ID3Hdr.v22_tag_length > 0) {
            if (m_ID3Hdr.v22_tag_length > len) {
                m_ID3Hdr.v22_tag_length -= len;
                return len;
            } // Throw it away
            else {
                uint32_t t = m_ID3Hdr.v22_tag_length;
                m_ID3Hdr.v22_tag_length = 0;
                return t;
            } // Throw it away
        }

        if (m_ID3Hdr.remainingHeaderBytes == 0) {
            m_controlCounter = MP3_LASTFRAMES;
            return 0;
        }

        ps_ptr<char> tag;
        tag.set_name("tag");
        ps_ptr<char> value;
        value.set_name("value");
        if (data[0] == 0) { // we are in padding
            m_controlCounter = MP3_LASTFRAMES;
            uint16_t padding = m_ID3Hdr.remainingHeaderBytes;
            m_ID3Hdr.remainingHeaderBytes = 0;
            return padding;
        }
        tag.copy_from(data, 3);
        m_ID3Hdr.v22_tag_length = bigEndian(data + 3, 3) + 6;
        value.copy_from(data + 7, std::min(m_ID3Hdr.v22_tag_length - 7, (size_t)1024));

        if (tag.starts_with("PIC")) { // image embedded in header
            size_t   pic_len = bigEndian(data + 3, 3);
            uint32_t pic_start = m_ID3Hdr.totalId3Size + m_ID3Hdr.id3Size - m_ID3Hdr.remainingHeaderBytes;

            m_ID3Hdr.APIC_vec.push_back(pic_start + 6);
            m_ID3Hdr.APIC_vec.push_back(pic_len);
        } else if (startsWith(m_ID3Hdr.tag, "SLT")) { // lyrics embedded in header
            if (m_dataMode == AUDIO_LOCALFILE) {

                ps_ptr<char> tmp;
                ps_ptr<char> content_descriptor;
                ps_ptr<char> syltBuff;
                bool         isBigEndian = true;
                int          idx = 0;

                m_ID3Hdr.SYLT.pos = m_ID3Hdr.id3Size - m_ID3Hdr.remainingHeaderBytes;
                m_ID3Hdr.SYLT.size = m_ID3Hdr.v22_tag_length;
                if (m_ID3Hdr.SYLT.size > len) return 0; // not enough data buffered yet, wait for more
                syltBuff.copy_from(data, m_ID3Hdr.SYLT.size);
                m_ID3Hdr.SYLT.text_encoding = syltBuff[0];
                memcpy(m_ID3Hdr.SYLT.lang, syltBuff.get() + 1, 3);
                m_ID3Hdr.SYLT.lang[3] = '\0';
                info(*this, Audio::evt_info, "Lyrics: text_encoding: {}, language: {}, size {}",
                     m_ID3Hdr.SYLT.text_encoding == 0   ? "ASCII"
                     : m_ID3Hdr.SYLT.text_encoding == 3 ? "UTF-8"
                                                        : "?",
                     m_ID3Hdr.SYLT.lang, m_ID3Hdr.SYLT.size);
                m_ID3Hdr.SYLT.time_stamp_format = syltBuff[4];
                m_ID3Hdr.SYLT.content_type = syltBuff[5];

                idx = 6;

                size_t descLen = 0;
                if (m_ID3Hdr.SYLT.text_encoding == 0 || m_ID3Hdr.SYLT.text_encoding == 3) { // utf-8
                    descLen = content_descriptor.copy_from(syltBuff.get() + idx);
                } else { // utf-16
                    descLen = content_descriptor.copy_from_utf16(syltBuff.get() + idx, isBigEndian);
                }
                if (descLen > 2) info(*this, Audio::evt_info, "Lyrics: content_descriptor: {}", content_descriptor.c_get());
                idx += descLen;

                while (idx < m_ID3Hdr.SYLT.size) {
                    // UTF-16LE, UTF-16BE
                    if (m_ID3Hdr.SYLT.text_encoding == 1 || m_ID3Hdr.SYLT.text_encoding == 2) {
                        idx += tmp.copy_from_utf16(syltBuff.get() + idx, isBigEndian);
                    } else {
                        // ISO-8859-1 / UTF-8
                        idx += tmp.copy_from(syltBuff.get() + idx);
                    }
                    if (idx + 4 <= m_ID3Hdr.SYLT.size) {
                        if (tmp.starts_with("\n")) tmp.remove_before(1);
                        uint32_t timestamp = bigEndian((uint8_t*)syltBuff.get() + idx, 4);
                        m_syltLines.push_back(std::move(tmp));
                        m_syltTimeStamp.push_back(timestamp);
                    }

                    idx += 4;
                }
                info(*this, Audio::evt_info, "audiofile contains synchronized lyrics");
                // for(int i = 0; i < m_syltLines.size(); i++){
                //     info(*this, evt_lyrics, "{:07} ms,   {}", m_syltTimeStamp[i], m_syltLines[i].c_get());
                // }
            }
        } else {
            showID3Tag(tag.c_get(), value.c_get());
        }

        m_ID3Hdr.remainingHeaderBytes -= m_ID3Hdr.v22_tag_length;

        return 0;
    }
    // -- end section V2.2 -----------

    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_LASTFRAMES) { // skip all ID3 metadata (mostly spaces)
        if (m_ID3Hdr.remainingHeaderBytes > len) {
            m_ID3Hdr.remainingHeaderBytes -= len;
            return len;
        } // Throw it away
        else {
            m_controlCounter = MP3_XING;
            return m_ID3Hdr.remainingHeaderBytes;
        } // Throw it away
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == MP3_XING) { //  exist another ID3tag?

        static const int samplerate_table[4][3] = {
            {11025, 12000, 8000},  // MPEG 2.5
            {0, 0, 0},             // reserved
            {22050, 24000, 16000}, // MPEG 2
            {44100, 48000, 32000}  // MPEG 1
        };

        static const int samples_per_frame[4][4] = {// layer:   0    1      2      3
                                                    /* V2.5 */ {0, 576, 1152, 384},
                                                    /* res. */ {0, 0, 0, 0},
                                                    /* V2   */ {0, 576, 1152, 384},
                                                    /* V1   */ {0, 1152, 1152, 384}};

        m_audioDataStart += m_ID3Hdr.id3Size;
        m_ID3Hdr.totalId3Size += m_ID3Hdr.id3Size;
        m_ID3Hdr.id3Size = 0;

        if ((*(data + 0) == 'I') && (*(data + 1) == 'D') && (*(data + 2) == '3')) {
            m_controlCounter = MP3_NEXTID3;
            m_ID3Hdr.numID3Header++;
            return 0;
        } else {
            // padding after ID3 body?
            size_t padding_counter = 0;
            while (padding_counter < len && data[padding_counter] == 0) { // big padding can have more rounds
                padding_counter++;
                m_audioDataStart++;
                m_audioDataSize--;
            }
            if (padding_counter) return padding_counter;

            m_controlCounter = MP3_OKAY; // 100 -> ok
            m_audioDataSize = m_audioFileSize - m_audioDataStart;

            uint32_t hdr = bigEndian(data, 4);
            if ((hdr & 0xFFE00000) != 0xFFE00000) AUDIO_LOG_ERROR("Syncword not found"); // check sync
            int versionID = (hdr >> 19) & 0x3;                                           // 0=MPEG2.5, 2=MPEG2, 3=MPEG1
            int layerIndex = (hdr >> 17) & 0x3;                                          // 1=Layer3
            int bitrateIdx = (hdr >> 12) & 0xF;
            int samplerateIdx = (hdr >> 10) & 0x3;
            int mode = (hdr >> 6) & 0x3; // 0=stereo,3=mono
            int samplerate = samplerate_table[versionID][samplerateIdx];
            int spf = samples_per_frame[versionID][layerIndex];
            AUDIO_LOG_DEBUG("spf {}, versionID {}, layerIndex {}", spf, versionID, layerIndex);

            // Xing or Info Header present?
            int8_t mp3_xing = specialIndexOf(data, "Xing", 50); // VBR
            int8_t mp3_info = specialIndexOf(data, "Info", 50); // CBR

            uint8_t xingPos = 0;
            if (mp3_xing > 0) xingPos = mp3_xing;
            if (mp3_info > 0) xingPos = mp3_info;

            if (xingPos > 0 && layerIndex == 1) { // layer III only
                uint32_t frames = bigEndian(data + xingPos + 8, 4);
                AUDIO_LOG_DEBUG("frames {}", frames);
                uint32_t bytes = bigEndian(data + xingPos + 12, 4);
                AUDIO_LOG_DEBUG("bytes {}", bytes);
                m_audio_file_duration = (static_cast<uint64_t>(frames) * spf) / samplerate; // may be 0 (if duration < 1s)
                if (m_audio_file_duration) m_nominal_bitrate = (static_cast<uint64_t>(bytes) * 8) / m_audio_file_duration;
                m_total_samples_in_file = m_audio_file_duration * samplerate;
            }

            if (m_nominal_bitrate == 0 && layerIndex == 1) { // no Xing/Info, Layer III
                uint64_t totalBytes = 0;
                uint64_t totalSamples = 0;
                size_t   pos = 0;
                int      frameCount = 0;

                while (pos + 4 <= len) {
                    uint32_t h = bigEndian(data + pos, 4);

                    if ((h & 0xFFE00000) != 0xFFE00000) break; // check sync

                    int ver = (h >> 19) & 0x3;
                    int layer = (h >> 17) & 0x3;
                    int brIdx = (h >> 12) & 0xF;
                    int srIdx = (h >> 10) & 0x3;
                    int padding = (h >> 9) & 0x1;

                    if (layer != 1 || brIdx == 0 || brIdx == 15 || srIdx == 3) break;

                    int sr = samplerate_table[ver][srIdx];
                    int samples = samples_per_frame[ver][layer];

                    uint32_t bitrate;

                    if (ver == 3) { // MPEG1
                        static constexpr uint16_t brTable[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
                        bitrate = brTable[brIdx];
                    } else { // MPEG2 / MPEG2.5
                        static constexpr uint16_t brTable[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
                        bitrate = brTable[brIdx];
                    }

                    uint32_t frameSize; // Frame size in bytes

                    if (ver == 3) { // MPEG1 Layer III
                        frameSize = (144000ULL * bitrate) / sr + padding;
                    } else { // MPEG2/2.5 Layer III
                        frameSize = (72000ULL * bitrate) / sr + padding;
                    }

                    if (frameSize < 4 || pos + frameSize > len) break;

                    totalBytes += frameSize;
                    totalSamples += samples;
                    frameCount++;
                    pos += frameSize;
                }

                if (frameCount > 0 && totalSamples > 0) {
                    if (totalSamples) m_nominal_bitrate = (totalBytes * 8ULL * samplerate) / totalSamples;
                    if (m_nominal_bitrate) m_audio_file_duration = (static_cast<uint64_t>(m_audioDataSize) * 8ULL) / (static_cast<uint64_t>(m_nominal_bitrate));
                    m_total_samples_in_file = m_audio_file_duration * samplerate;
                    AUDIO_LOG_DEBUG("MP3 frame analysis: {} frames, {} bytes, bitrate {} bit/s, duration {} s", frameCount, totalBytes, m_nominal_bitrate, m_audio_file_duration);
                }
            }

            if (m_ID3Hdr.APIC_vec.size()) { // if we have a APIC
                info(*this, Audio::evt_image, m_ID3Hdr.APIC_vec);
                m_ID3Hdr.APIC_vec.clear();
                AUDIO_LOG_DEBUG("m_ID3Hdr.totalId3Size {}, m_audioDataStart {}", m_ID3Hdr.totalId3Size, m_audioDataStart);
                if (m_ID3Hdr.totalId3Size != m_audioDataStart) audioFileSeek(m_audioDataStart);
            }
            m_ID3Hdr.numID3Header = 0;
            m_ID3Hdr.totalId3Size = 0;
            m_ID3Hdr.iBuff.reset();
            return 0;
        }
    }
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::read_M4A_Header(uint8_t* data, size_t len) {
    bool         atom_struct = false;
    ps_ptr<char> atom_name;
    ps_ptr<char> atom_size;
    uint32_t     idx = 0;

    /*
         ftyp
           | - moov  -> trak -> ... -> mp4a contains raw block parameters
           |    L... -> ilst  contains artist, composer ....
         free (optional) // jump to another atoms at the end of mdat
           |
         mdat contains the audio data                                                      */

    if (m_controlCounter != M4A_BEGIN && m_m4aHdr.retvalue) { // Ignore pending skips from the previous file.
        if (m_m4aHdr.retvalue > UINT16_MAX) {
            int res = audioFileSeek(m_m4aHdr.headerSize);
            if (res >= 0) {
                AUDIO_LOG_INFO("skip {} bytes", m_m4aHdr.retvalue);
                InBuff.reset();
                m_m4aHdr.retvalue = 0;
                return 0;
            }
        }
        if (m_m4aHdr.retvalue > len) {
            m_m4aHdr.retvalue -= len;
            m_m4aHdr.cnt += len;
            return len;
        } else {
            size_t tmp = m_m4aHdr.retvalue;
            m_m4aHdr.retvalue = 0;
            m_m4aHdr.cnt += tmp;
            return tmp;
        }
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_BEGIN) { // init
        memset(&m_m4aHdr, 0, sizeof(audiolib::m4aHdr_t));

        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);

        if (atom_name.equals("ftyp")) {
            if (atom_struct) {
                AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, (uint32_t)atom_size.to_uint32(16), m_m4aHdr.headerSize + (size_t)atom_size.to_uint32(16));
                m_m4aHdr.sizeof_ftyp = atom_size.to_uint32(16);
            }
            m_controlCounter = M4A_FTYP;
        } else {
            AUDIO_LOG_ERROR("begin: ftyp not found");
            stopSong();
            return -1;
        }
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_FTYP) { /* check_m4a_file */

        int m4a = specialIndexOf(data, "M4A ", 20);
        int isom = specialIndexOf(data, "isom", 20);
        int mp42 = specialIndexOf(data, "mp42", 20);

        if ((m4a != 8) && (isom != 8) && (mp42 != 8)) {
            AUDIO_LOG_ERROR("subtype 'MA4 ', 'isom' or 'mp42' expected, but found '{} '", (data + 8));
            stopSong();
            return -1;
        }

        m_m4aHdr.retvalue += m_m4aHdr.sizeof_ftyp;
        m_m4aHdr.headerSize += m_m4aHdr.sizeof_ftyp;
        m_controlCounter = M4A_CHK;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_CHK) { /* check  Tag */
        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);

        if (atom_name.equals("moov")) {
            if (!m_m4aHdr.mdat_seen) m_m4aHdr.progressive = true; // moov before mdat
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_moov = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MOOV;
            return 0;
        }

        if (atom_name.equals("mdat")) {
            m_m4aHdr.mdat_seen = true;
            if (!m_m4aHdr.progressive) {
                m_m4aHdr.mdat_startPos = m_m4aHdr.headerSize + 8;
                m_m4aHdr.sizeof_mdat = atom_size.to_uint32(16);
                if (atom_struct) {
                    AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.mdat_startPos, m_m4aHdr.sizeof_mdat, m_m4aHdr.mdat_startPos + m_m4aHdr.sizeof_mdat);
                }
                info(*this, Audio::evt_info, "Audiofile is non progressive");
                m_m4aHdr.retvalue += m_m4aHdr.sizeof_mdat;
                m_m4aHdr.headerSize += m_m4aHdr.sizeof_mdat;
                return 0;
                stopSong();
                return -1;
            }
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_mdat = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MDAT;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        m_m4aHdr.sizeof_moov -= atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_MOOV) { // moov
        if (atom_struct) { AUDIO_LOG_WARN("moov size remain {}", m_m4aHdr.sizeof_moov); }
        if (m_m4aHdr.sizeof_moov == 0) {
            if (m_m4aHdr.progressive) {
                m_controlCounter = M4A_CHK;
                AUDIO_LOG_DEBUG("goto CHK");
            } else {
                audioFileSeek(0); // non progressive, back to mdat
                InBuff.reset();
                m_m4aHdr.headerSize = m_m4aHdr.mdat_startPos;
                m_m4aHdr.retvalue = m_m4aHdr.mdat_startPos; // set InBuff.getReadPtr to audiodatastart
                if (atom_struct) AUDIO_LOG_WARN("goto MDAT at {}", m_m4aHdr.mdat_startPos + 8);
                m_controlCounter = M4A_MDAT;
            }
            return 0;
        } // go back

        atom_name.copy_from(data + 4, 4);
        atom_size.big_endian(data, 4);
        m_m4aHdr.sizeof_moov -= atom_size.to_uint32(16);

        if (atom_name.equals("trak")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_trak = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_TRAK;
            return 0;
        }

        if (atom_name.equals("udta")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_udta = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_UDTA;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_TRAK) { // trak
        if (atom_struct) { AUDIO_LOG_WARN("trak size remain {}", m_m4aHdr.sizeof_trak); }
        if (m_m4aHdr.sizeof_trak == 0) {
            m_controlCounter = M4A_MOOV;
            return 0;
        } // go back

        atom_name.copy_from(data + 4, 4);
        atom_size.big_endian(data, 4);
        m_m4aHdr.sizeof_trak -= atom_size.to_uint32(16);

        if (atom_name.equals("mdia")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_mdia = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MDIA;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_MDIA) { // mdia
        if (atom_struct) { AUDIO_LOG_WARN("mdia size remain {}", m_m4aHdr.sizeof_mdia); }
        if (m_m4aHdr.sizeof_mdia == 0) {
            m_controlCounter = M4A_TRAK;
            return 0;
        } // go back

        atom_name.copy_from(data + 4, 4);
        atom_size.big_endian(data, 4);
        m_m4aHdr.sizeof_mdia -= atom_size.to_uint32(16);

        if (atom_name.equals("mdhd")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_mdhd = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MDHD;
            return 0;
        }

        if (atom_name.equals("minf")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_minf = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MINF;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_MINF) { // minf
        if (atom_struct) { AUDIO_LOG_WARN("minf size remain {}", m_m4aHdr.sizeof_minf); }
        if (m_m4aHdr.sizeof_minf == 0) {
            m_controlCounter = M4A_MDIA;
            return 0;
        } // go back

        atom_name.copy_from(data + 4, 4);
        atom_size.big_endian(data, 4);
        m_m4aHdr.sizeof_minf -= atom_size.to_uint32(16);

        if (atom_name.equals("stbl")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_stbl = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_STBL;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_MDHD) { // mdhd
        if (atom_struct) { AUDIO_LOG_WARN("mdhd size remain {}", m_m4aHdr.sizeof_mdhd); }
        if (m_m4aHdr.sizeof_mdhd == 0) {
            m_controlCounter = M4A_MDIA;
            return 0;
        } // go back

        ps_ptr<char> mdhd_buffer;                          // read ESDS content in a buffer
        mdhd_buffer.copy_from(data, m_m4aHdr.sizeof_mdhd); // read MDHD content (without header)
                                                           //    mdhd_buffer.hex_dump(m_m4aHdr.sizeof_mdhd);
                                                           /* version;           1 Byte  offset 0   0 -> 32 bit, 1 -> 64 bit
                                                              flags[3];          3 Bytes offset 1
                                                              creation_time;     4 Bytes offset 4
                                                              modification_time; 4 Bytes offset 8
                                                              timescale;         4 Bytes offset 12
                                                              duration;          4 Bytes offset 16
                                                              language;          2 Bytes offset 20
                                                              pre_defined;       2 Bytes offset 22 */
        m_m4aHdr.timescale = bigEndian((uint8_t*)mdhd_buffer.get() + 12, 4);
        m_m4aHdr.duration = bigEndian((uint8_t*)mdhd_buffer.get() + 16, 4);
        if (m_m4aHdr.timescale) { m_audio_file_duration = m_m4aHdr.duration / m_m4aHdr.timescale; }
        m_m4aHdr.retvalue += m_m4aHdr.sizeof_mdhd;
        m_m4aHdr.headerSize += m_m4aHdr.sizeof_mdhd;
        m_controlCounter = M4A_MDIA;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_STBL) { // minf
        if (atom_struct) { AUDIO_LOG_WARN("stbl size remain {}", m_m4aHdr.sizeof_stbl); }
        if (m_m4aHdr.sizeof_stbl == 0) {
            m_controlCounter = M4A_MINF;
            return 0;
        } // go back

        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);
        m_m4aHdr.sizeof_stbl -= atom_size.to_uint32(16);

        if (atom_name.equals("stsd")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            uint8_t header_size = 8;
            m_m4aHdr.sizeof_stsd = atom_size.to_uint32(16) - 8 - header_size;
            m_m4aHdr.retvalue += 8 + header_size;
            m_m4aHdr.headerSize += 8 + header_size;
            m_controlCounter = M4A_STSD;
            return 0;
        }

        if (atom_name.equals("stsz")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            uint8_t header_size = 8;
            m_m4aHdr.sizeof_stsz = atom_size.to_uint32(16) - 8 - header_size;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_STSZ;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_STSD) {
        if (atom_struct) { AUDIO_LOG_WARN("stsd size remain {}", m_m4aHdr.sizeof_stsd); }
        if (m_m4aHdr.sizeof_stsd == 0) {
            m_controlCounter = M4A_STBL;
            return 0;
        } // go back

        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);
        m_m4aHdr.sizeof_stsd -= atom_size.to_uint32(16);

        if (atom_name.equals("mp4a")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_mp4a = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_MP4A;
            return 0;
        }

        if (atom_name.equals("alac")) {
            AUDIO_LOG_ERROR("Apple loseless audio codec (ALAC) not supported");
            stopSong();
            return 0;
        }

        if (atom_name.equals("ac-3")) {
            AUDIO_LOG_ERROR("Dolby Digital not supported");
            stopSong();
            return 0;
        }

        if (atom_name.equals("ec-3")) {
            AUDIO_LOG_ERROR("Dolby Digital Plud not supported");
            stopSong();
            return 0;
        }

        if (atom_name.equals("Opus")) {
            // todo
            stopSong();
            return 0;
        }

        if (atom_name.equals("mp3 ")) {
            // todo
            stopSong();
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_CHPL) {
        if (atom_struct) { AUDIO_LOG_WARN("chpl size remain {}", m_m4aHdr.sizeof_chpl); }
        if (m_m4aHdr.sizeof_chpl == 0) {
            m_controlCounter = M4A_UDTA;
            return 0;
        } // go back

        ps_ptr<char> title_name;
        // data[0] version
        // data[1] 4 flags
        uint32_t nr_of_chapters = bigEndian(data + 5, 4); // Number of chapters
        // data[9] uint64 timestamp
        uint8_t title_length = data[17];
        title_name.copy_from(data + 18, title_length);

        info(*this, Audio::evt_info, "Number of chapters: {}", nr_of_chapters);
        info(*this, Audio::evt_info, "Chapter name: {}", title_name.c_get());

        m_m4aHdr.retvalue += m_m4aHdr.sizeof_chpl;
        m_m4aHdr.headerSize += m_m4aHdr.sizeof_chpl;
        m_m4aHdr.sizeof_chpl = 0; // there are no subatoms
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_MP4A) {
        if (atom_struct) { AUDIO_LOG_WARN("mp4a size remain {}", m_m4aHdr.sizeof_mp4a); }
        if (m_m4aHdr.sizeof_mp4a == 0) {
            m_controlCounter = M4A_STSD;
            return 0;
        } // go back

        if (!m_m4aHdr.sample_rate) { // read the header first
            // data[0]...[5] reserved
            // data[6] & [7] Data reference buffer_index
            // data[8]...[15] reserved
            m_m4aHdr.channel_count = data[16] * 256 + data[17];
            AUDIO_LOG_DEBUG("channels {}", m_m4aHdr.channel_count);
            m_m4aHdr.sample_size = data[18] * 256 + data[19];
            AUDIO_LOG_DEBUG("bit per sample {}", m_m4aHdr.sample_size);
            // data[20]...data[23] reserved
            m_m4aHdr.sample_rate = data[24] * 256 + data[25];
            AUDIO_LOG_DEBUG("sample rate {}", m_m4aHdr.sample_rate);
            // data[26]...data[27] sample rate fixed point is 0x00, 0x00
            m_m4aHdr.offset = 28;
            m_m4aHdr.retvalue += m_m4aHdr.offset;
            m_m4aHdr.headerSize += m_m4aHdr.offset;
            m_m4aHdr.sizeof_mp4a -= m_m4aHdr.offset;
            return 0;
        }
        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);
        m_m4aHdr.sizeof_mp4a -= atom_size.to_uint32(16);

        if (atom_name.equals("esds")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_esds = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_ESDS;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_UDTA) { // udta
        if (atom_struct) { AUDIO_LOG_WARN("udta size remain {}", m_m4aHdr.sizeof_udta); }
        if (m_m4aHdr.sizeof_udta == 0) {
            m_controlCounter = M4A_MOOV;
            return 0;
        } // go back

        atom_size.big_endian(data, 4);
        atom_name.copy_from(data + 4, 4);
        m_m4aHdr.sizeof_udta -= atom_size.to_uint32(16);

        if (atom_name.equals("meta")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_meta = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_META;
            return 0;
        }

        if (atom_name.equals("chpl")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_chpl = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_CHPL;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_META) { // meta
        if (atom_struct) { AUDIO_LOG_WARN("meta size remain {}", m_m4aHdr.sizeof_meta); }
        if (m_m4aHdr.sizeof_meta == 0) {
            m_controlCounter = M4A_UDTA;
            return 0;
        } // go back,  4bytes typ + 4 bytes size

        if (!m_m4aHdr.version_flags) {
            // 0x00, 0x00, 0x00, 0x94, 0x6D, 0x65, 0x74, 0x61, 0x00, 0x00, 0x00, 0x00,
            //  size                 |   m    e     t     a  |     flags
            m_m4aHdr.version_flags = true;
            m_m4aHdr.sizeof_meta -= 4;
            m_m4aHdr.retvalue += 4;
            m_m4aHdr.headerSize += 4;
            idx += 4;
        }
        atom_size.big_endian(data + idx, 4);
        atom_name.copy_from(data + 4 + idx, 4);
        m_m4aHdr.sizeof_meta -= atom_size.to_uint32(16);

        if (atom_name.equals("ilst")) {
            if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
            m_m4aHdr.sizeof_ilst = atom_size.to_uint32(16) - 8;
            m_m4aHdr.retvalue += 8;
            m_m4aHdr.headerSize += 8;
            m_controlCounter = M4A_ILST;
            return 0;
        }

        if (atom_struct) { AUDIO_LOG_WARN("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), m_m4aHdr.headerSize, atom_size.to_uint32(16), m_m4aHdr.headerSize + atom_size.to_uint32(16)); }
        m_m4aHdr.retvalue += atom_size.to_uint32(16);
        m_m4aHdr.headerSize += atom_size.to_uint32(16);
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_ESDS) {                    // Elementary Stream Descriptor
        ps_ptr<char> esds_buffer;                          // read ESDS content in a buffer
        esds_buffer.copy_from(data, m_m4aHdr.sizeof_esds); // read ESDS content (without header)
        // esds_buffer.hex_dump(m_m4aHdr.sizeof_esds);

        // search for decoderConfigDescriptor (tag 0x04)
        int32_t dec_config_descriptor_offset = esds_buffer.special_index_of("\x04\x80\x80\x80", 4, (uint32_t)m_m4aHdr.sizeof_esds);
        if (dec_config_descriptor_offset > 0) {                                                                     // decoderConfigDescriptor found
            uint8_t dec_config_descriptor_length = ((uint8_t*)esds_buffer.get())[dec_config_descriptor_offset + 4]; // Length after Tag + 3 Extended Length Bytes
            m_m4aHdr.objectTypeIndicator = ((uint8_t*)esds_buffer.get())[dec_config_descriptor_offset + 5];         // 0x40 (AAC)
            m_m4aHdr.streamType = ((uint8_t*)esds_buffer.get())[dec_config_descriptor_offset + 6];                  // 0x05 (Audio)
            m_m4aHdr.bufferSizeDB = bigEndian((uint8_t*)esds_buffer.get() + dec_config_descriptor_offset + 7, 3);   // 24 bit
            m_m4aHdr.maxBitrate = bigEndian((uint8_t*)esds_buffer.get() + dec_config_descriptor_offset + 10, 4);    // 32 bit
            m_m4aHdr.nomBitrate = bigEndian((uint8_t*)esds_buffer.get() + dec_config_descriptor_offset + 14, 4);    // 32 bit
            // info(*this, Audio::evt_info, "maxBitrate {}, nominalBitrate {}", m_m4aHdr.maxBitrate, m_m4aHdr.nomBitrate);
        }

        // search for decoderspecificinfo (tag 0x05)
        int32_t dec_specific_offset = esds_buffer.special_index_of("\x05\x80\x80\x80", 4, m_m4aHdr.sizeof_esds);
        if (dec_specific_offset >= 0) {                                                           // decoderSpecificInfo found
            uint8_t dec_specific_length = ((uint8_t*)esds_buffer.get())[dec_specific_offset + 4]; // Länge nach Tag + 3 Extended Length Bytes
            AUDIO_LOG_DEBUG("DecoderSpecificInfo found at offset {}, length: {}", dec_specific_offset, dec_specific_length);

            // extract decoderSpecificInfo-data
            ps_ptr<char> dec_specific_data;
            dec_specific_data.alloc(dec_specific_length, "dec_specific_data");
            memcpy(dec_specific_data.get(), (uint8_t*)esds_buffer.get() + dec_specific_offset + 5, dec_specific_length);
            m_m4aHdr.aac_profile = (uint8_t)dec_specific_data.get()[0] >> 3;
            if (m_m4aHdr.aac_profile > 4) {
                AUDIO_LOG_ERROR("unsupported AAC Profile {}", m_m4aHdr.aac_profile);
                stopSong();
                return 0;
            }
            AUDIO_LOG_DEBUG("DecoderSpecificInfo data: 0x{:02X} 0x{:02X}", (uint8_t)dec_specific_data.get()[0], (uint8_t)dec_specific_data.get()[1]);
            char profile[5][33] = {"unknown", "AAC Main", "AAC LC (Low Complexity)", "AAC SSR (Scalable Sample Rate)", "AAC LTP (Long Term Prediction)"};
            info(*this, Audio::evt_info, "AAC Profile: {}", profile[m_m4aHdr.aac_profile]);
            info(*this, Audio::evt_info, "AAC Channels; {}", m_m4aHdr.channel_count);
            info(*this, Audio::evt_info, "AAC Sample Rate: {}", m_m4aHdr.sample_rate);
            info(*this, Audio::evt_info, "AAC Bits Per Sample: {}", m_m4aHdr.sample_size);
            m_M4A_chConfig = m_m4aHdr.channel_count;
            m_M4A_sampleRate = m_m4aHdr.sample_rate;
            m_M4A_objectType = m_m4aHdr.aac_profile;
        } else {
            AUDIO_LOG_WARN("No DecoderSpecificInfo found in esds");
        }
        m_m4aHdr.retvalue += m_m4aHdr.sizeof_esds;
        m_m4aHdr.headerSize += m_m4aHdr.sizeof_esds;
        m_controlCounter = M4A_MP4A;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_ILST) {

        auto parse_m4a_timestamp = [&](const char* s) {
            if (!s || *s != '[') return -1;
            int mm = 0, ss = 0, hh = 0;
            if (sscanf(s, "[%d:%d.%d]", &mm, &ss, &hh) == 3) { return mm * 60000 + ss * 1000 + hh * 10; }
            return -1;
        };

        struct TagInfo { // Definition of the Taginfo structure for iTunes-style metadata
            const uint8_t tag[4];
            const char*   name;
            const char*   descr;
        };
        const TagInfo tags[] = {
            // List of all usual tags
            {{0xA9, 0x6E, 0x61, 0x6D}, "©nam", "Title"},      {{0xA9, 0x41, 0x52, 0x54}, "©ART", "Artist"},           {{0xA9, 0x61, 0x72, 0x74}, "©art", "Artist"},
            {{0xA9, 0x61, 0x6C, 0x62}, "©alb", "Album"},      {{0xA9, 0x74, 0x6F, 0x6F}, "©too", "Encoder"},          {{0xA9, 0x63, 0x6D, 0x74}, "©cmt", "Comment"},
            {{0xA9, 0x77, 0x72, 0x74}, "©wrt", "Composer"},   {{0x74, 0x6D, 0x70, 0x6F}, "tmpo", "Tempo (BPM)"},      {{0x74, 0x72, 0x6B, 0x6E}, "trkn", "Track-Number"},
            {{0xA9, 0x64, 0x61, 0x79}, "©day", "Year"},       {{0x63, 0x70, 0x69, 0x6C}, "cpil", "Compilation-Flag"}, {{0x61, 0x41, 0x52, 0x54}, "aART", "Album Artist"},
            {{0xA9, 0x67, 0x65, 0x6E}, "©gen", "Genre"},      {{0x63, 0x6F, 0x76, 0x72}, "covr", "Cover Art"},        {{0x64, 0x69, 0x73, 0x6B}, "disk", "Disk-Nummer"},
            {{0xA9, 0x6C, 0x79, 0x72}, "©lyr", "Songtext"},   {{0xA9, 0x70, 0x72, 0x74}, "cprt", "Copyright"},        {{0x67, 0x6E, 0x72, 0x65}, "gnre", "Genre-ID"},
            {{0x72, 0x74, 0x6E, 0x67}, "rtng", "Evaluation"}, {{0x70, 0x67, 0x61, 0x70}, "pgap", "Gapless Playback"},
        };
        const size_t tags_count = sizeof(tags) / sizeof(tags[0]); // Number of tags

        ps_ptr<char> id3tag;
        ps_ptr<char> lyricsBuffer;
        uint32_t     pos = m_m4aHdr.headerSize;
        uint32_t     consumed = 0;
        while (true) {
            atom_size.big_endian(data + consumed, 4);
            atom_name.copy_from(data + 4 + consumed, 4);
            uint32_t as = atom_size.to_uint32(16);
            AUDIO_LOG_DEBUG("atom {} @ {}, size: {}, ends @ {}", atom_name.c_get(), pos, as, pos + as);
            m_m4aHdr.ilst_pos += as;
            pos += as;
            consumed += as;

            // 0x00, 0x00, 0x00, 0x1C, 0xA9, 0x64, 0x61, 0x79, 0x00, 0x00, 0x00, 0x14, 0x64, 0x61, 0x74, 0x61, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x32, 0x30, 0x32, 0x32,
            //     sub atom length   |   ©    d     a     y  |  sub sub atom length  |  d     a     t     a  | data type   1->UTF-8  |   reserved            |  2     0     2     2

            ps_ptr<char> sa; // sub atom
            sa.copy_from(data + consumed - as, std::min(as, (uint32_t)1024));

            char san[5] = {0};  // sub atom name
            char ssan[5] = {0}; // sub sub atom name (should be 'data')
            strncpy(san, &sa[4], 4);
            strncpy(ssan, &sa[12], 4);
            uint32_t ssal = bigEndian((uint8_t*)&sa[8], 4); // sub sub atom length
            uint32_t dty = bigEndian((uint8_t*)&sa[16], 4); // data type 1-UTF8
            if (strncmp(ssan, "data", 4) == 0) {
                for (int i = 0; i < tags_count; i++) {
                    if (memcmp(san, tags[i].tag, 4) == 0) {
                        id3tag.reset();
                        if (dty == 0 && strlen(&sa[24]) > 0) {
                            if (strcmp(san, "covr") == 0) {
                                m_m4aHdr.picLen = as - 24;
                                m_m4aHdr.picPos = pos + 24 - as;
                                AUDIO_LOG_DEBUG("cover jpeg start: {}, len {}", m_m4aHdr.picPos, m_m4aHdr.picLen);
                            }
                            id3tag.assignf("{}: {}", tags[i].descr, &sa[24]); // binary
                        } else if (dty == 1 && strlen(&sa[24]) > 0)
                            id3tag.assignf("{}: {}", tags[i].descr, &sa[24]); // UTF-8 Text
                        else if (dty == 0x0D) {
                            m_m4aHdr.picLen = as - 24;
                            m_m4aHdr.picPos = pos + 24 - as;
                            AUDIO_LOG_DEBUG("cover jpeg start: {}, len {}", m_m4aHdr.picPos, m_m4aHdr.picLen);
                        } // jpeg
                        else if (dty == 0x0E) {
                            m_m4aHdr.picLen = as - 24;
                            m_m4aHdr.picPos = pos + 24 - as;
                            AUDIO_LOG_WARN("cover png start: {}, len {}", m_m4aHdr.picPos, m_m4aHdr.picLen);
                        } // png
                        else if (dty == 21) {
                            if (memcmp(tags[i].tag, "cpil", 4) == 0) { break; } // Compilation Flag
                            if (memcmp(tags[i].tag, "pgap", 4) == 0) { break; } // Gapless Playback
                            if (memcmp(tags[i].tag, "rtng", 4) == 0) { break; } // Evaluation
                        }
                        if (id3tag.valid()) { info(*this, Audio::evt_id3data, "{}", id3tag.get()); }
                        if (strcmp(tags[i].descr, "Songtext") == 0) { lyricsBuffer.copy_from(&sa[24]); }
                        break;
                    }
                }
            } else
                AUDIO_LOG_DEBUG("{} tag not supported", san);

            if (consumed > len + m_m4aHdr.ilst_already_consumed) { // ILST > len can happen
                m_m4aHdr.ilst_already_consumed += len;
                m_m4aHdr.retvalue = consumed;
                m_m4aHdr.headerSize += consumed;
                m_controlCounter = M4A_ILST;
                return 0;
            }

            if (m_m4aHdr.sizeof_ilst <= m_m4aHdr.ilst_pos) {

                ps_ptr<char> tmp; // last todo if we have lyrics
                ps_ptr<char> timestamp;
                timestamp.alloc(12, "timestamp");
                if (lyricsBuffer.valid()) {
                    lyricsBuffer.remove_prefix("LYRICS=");
                    idx = 0;
                    while (idx < lyricsBuffer.size()) {
                        int pos = lyricsBuffer.index_of('\n', idx);
                        if (pos == -1) break;
                        int len = pos - idx + 1;
                        tmp.copy_from(lyricsBuffer.get() + idx, len);
                        idx += len;
                        if (tmp.ends_with("\n")) tmp.truncate_at('\n');
                        // tmp content e.g.: [00:27.07]Jetzt kommt die Zeit
                        //                   [00:28.84]Auf die ihr euch freut
                        timestamp.copy_from(tmp.get(), 10);

                        int ms = parse_m4a_timestamp(timestamp.c_get());

                        // timestamp.remove_chars("[]:.");
                        // timestamp.append("0"); // to ms 0028840
                        tmp.remove_before(10, true);
                        if (tmp.strlen() > 0) {
                            m_syltLines.push_back(std::move(tmp));
                            m_syltTimeStamp.push_back(ms);
                        }
                    }
                    info(*this, Audio::evt_info, "audiofile contains synchronized lyrics");
                    // for(int i = 0; i < m_syltLines.size(); i++){
                    //     info(*this, evt_lyrics, "{:07} ms,   {}", m_syltTimeStamp[i], m_syltLines[i].c_get());
                    // }
                }
                m_m4aHdr.retvalue = consumed;
                m_m4aHdr.headerSize += consumed;
                m_controlCounter = M4A_META;
                break;
            }
        }
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_controlCounter == M4A_STSZ) {
        uint8_t version = data[0];
        (void)version;
        uint32_t flags = bigEndian(data + 1, 3);
        (void)flags;
        uint32_t sample_size = bigEndian(data + 4, 4);
        (void)sample_size;
        m_m4aHdr.stsz_num_entries = bigEndian(data + 8, 4);
        m_m4aHdr.stsz_table_pos = m_m4aHdr.headerSize + 12;
        m_m4aHdr.retvalue += m_m4aHdr.sizeof_stsz + 8;
        m_m4aHdr.headerSize += m_m4aHdr.sizeof_stsz + 8;
        m_controlCounter = M4A_STBL;
        return 0;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    uint8_t extLen = 0;
    if (m_controlCounter == M4A_MDAT) { // mdat
        // ps_ptr<char> hd;
        // hd.copy_from(data, 30);
        // hd.hex_dump(30);
        m_audioDataSize = m_m4aHdr.sizeof_mdat; // length of this atom

        // Extended Size
        // 00 00 00 01 6D 64 61 74 00 00 00 00 00 00 16 64
        //        0001  m  d  a  t                    5732

        if (m_audioDataSize == 1) { // Extended Size
            m_audioDataSize = bigEndian(data + 8, 8);
            m_audioDataSize -= 16;
            extLen = 8;
        } else {
            m_audioDataSize -= 8;
        }
        m_m4aHdr.retvalue = extLen;
        m_m4aHdr.headerSize += extLen;
        m_controlCounter = M4A_AMRDY; // last step before starting the audio
        return 0;
    }

    if (m_controlCounter == M4A_AMRDY) { // almost ready
        m_audioDataStart = m_m4aHdr.headerSize;
        if (m_m4aHdr.picLen) {
            size_t                pos = m_audioFilePosition;
            std::vector<uint32_t> vec;
            vec.push_back(m_m4aHdr.picPos);
            vec.push_back(m_m4aHdr.picLen);
            info(*this, Audio::evt_image, vec);
            vec.clear();
            audioFileSeek(pos); // the filepointer could have been changed by the user, set it back
        }
        m_stsz_numEntries = m_m4aHdr.stsz_num_entries;
        m_stsz_position = m_m4aHdr.stsz_table_pos;
        if (m_audio_file_duration) { m_nominal_bitrate = (m_audioDataSize * 8) / m_audio_file_duration; }

        m_controlCounter = M4A_OKAY; // that's all
        return 0;
    }
    // this section should never be reached
    AUDIO_LOG_ERROR("error");
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
size_t Audio::process_m3u8_ID3_Header(uint8_t* packet) {
    uint8_t  ID3version;
    size_t   id3Size;
    bool     m_f_unsync = false, m_f_exthdr = false;
    uint64_t current_timestamp = 0;

    (void)m_f_unsync;        // suppress -Wunused-variable
    (void)current_timestamp; // suppress -Wunused-variable

    if (specialIndexOf(packet, "ID3", 4) != 0) { // ID3 not found
        // AUDIO_LOG_INFO("m3u8 file has no mp3 tag");
        return 0; // error, no ID3 signature found
    }
    ID3version = *(packet + 3);
    switch (ID3version) {
        case 2:
            m_f_unsync = (*(packet + 5) & 0x80);
            m_f_exthdr = false;
            break;
        case 3:
        case 4:
            m_f_unsync = (*(packet + 5) & 0x80); // bit7
            m_f_exthdr = (*(packet + 5) & 0x40); // bit6 extended header
            break;
    };
    id3Size = bigEndian(&packet[6], 4, 7); //  ID3v2 size  4 * %0xxxxxxx (shift left seven times!!)
    id3Size += 10;
    // AUDIO_LOG_INFO("ID3 framesSize: {}", id3Size);
    // AUDIO_LOG_INFO("ID3 version: 2.{}", ID3version);

    if (m_f_exthdr) {
        AUDIO_LOG_ERROR("ID3 extended header in m3u8 files not supported");
        return 0;
    }
    // AUDIO_LOG_INFO("ID3 normal frames");

    if (specialIndexOf(&packet[10], "PRIV", 5) != 0) { // tag PRIV not found
        AUDIO_LOG_ERROR("tag PRIV in m3u8 Id3 Header not found");
        return 0;
    }
    // if tag PRIV exists assume content is "com.apple.streaming.transportStreamTimestamp"
    // a time stamp is expected in the header.

    current_timestamp = (double)bigEndian(&packet[69], 4) / 90000; // seconds

    return id3Size;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::stopSong() {
    m_f_lockInBuffer = true; // wait for the decoding to finish, prevent new decoding
    m_f_stopRequested = false;
    m_f_restartRequested = false;

    uint32_t currTime = getAudioCurrentTime();
    bool     ownMutex = (xTaskGetCurrentTaskHandle() == m_audioTaskHandle); // called from audioTask? yes --> ignore the semaphore

    if (ownMutex || xSemaphoreTake(mutex_audioTaskIsDecoding, pdMS_TO_TICKS(1000)) == pdTRUE) {

        if (m_f_running) {
            m_f_running = false;

            if (m_client->connected()) {
                if (isStream()) { info(*this, Audio::evt_info, "Closing web stream \"{}\"", m_lastHost.c_get()); }
                if (isFile()) { info(*this, Audio::evt_info, "Closing web file \"{}\"", m_lastHost.c_get()); }
            }
            m_client->stop(); // also when the server has already closed: frees the socket and the TLS session
            client.stop();
            clientsecure.stop();
            m_plClient.stop();
            m_plClientSecure.stop();
            m_plHost.reset();
            m_segHost.reset();
            m_f_lastRequestPl = false;
            if (m_audiofile) {
                info(*this, Audio::evt_info, "Closing audio file \"{}\"", m_audiofile.name());
                m_audiofile.close();
            }
        }

        m_dataMode = AUDIO_NONE;
        m_streamType = ST_NONE;
        m_playlistFormat = FORMAT_NONE;
        settings.FILE_LOOP_COUNTER = 0;
        destroy_decoder();

        if (!ownMutex) { xSemaphoreGive(mutex_audioTaskIsDecoding); }
    } else {
        AUDIO_LOG_WARN("was unable to obtain the semaphore");
    }
    m_f_lockInBuffer = false;
    return currTime;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::pauseResume() {
    xSemaphoreTake(mutex_audioTask, 0.3 * configTICK_RATE_HZ);
    bool retVal = false;
    if (isFile() || isStream()) {
        m_f_running = !m_f_running;
        retVal = true;
        if (!m_f_running) {
            m_outBuff.clear();
            memset(m_resamplesBuff.get(), 0, m_resamplesBuffSize * sizeof(int16_t)); // Clear SamplesBuffer
            m_validSamples = 0;
            m_caSa.sourceWordsConsumed = 0;
            m_caSa.resampled = false;
        }
    }
    xSemaphoreGive(mutex_audioTask);
    return retVal;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
audiolib::BiquadCoeffs Audio::makeButterworthLPF_Q31(float fs) { // Calculation of the biquad coefficients for the resampler

    float fc = 0.45f * fs;
    if (fc > 20000.0f) fc = 20000.0f; // absolute upper limit (security)
    if (fc < 3000.0f) fc = 3000.0f;   // absolute lower limit (prevents “thin” sound)

    constexpr float Q = 0.70710678f;

    float w0 = 2.0f * M_PI * fc / fs;
    float cw = cosf(w0);
    float sw = sinf(w0);
    float alpha = sw / (2.0f * Q);

    float b0 = (1.0f - cw) * 0.5f;
    float b1 = 1.0f - cw;
    float b2 = (1.0f - cw) * 0.5f;
    float a0 = 1.0f + alpha;
    float a1 = -2.0f * cw;
    float a2 = 1.0f - alpha;

    // normalize
    b0 /= a0;
    b1 /= a0;
    b2 /= a0;
    a1 /= a0;
    a2 /= a0;

    // convert to Q31
    constexpr float Q31 = 2147483648.0f; // 2^31

    audiolib::BiquadCoeffs c;
    c.b0 = (int32_t)lrintf(b0 * Q31);
    c.b1 = (int32_t)lrintf(b1 * Q31);
    c.b2 = (int32_t)lrintf(b2 * Q31);
    c.a1 = (int32_t)lrintf(a1 * Q31);
    c.a2 = (int32_t)lrintf(a2 * Q31);

    return c;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::resampleI2Soutput(audiolib::resampler_t& rs, int32_t* input, uint32_t inputSamples, int32_t* output) {

    auto lerp_q32 = [&](int32_t a, int32_t b, uint32_t frac) -> int32_t { return a + (int32_t)(((int64_t)(b - a) * frac) >> 32); };
    auto biquadProcess = [&](audiolib::Biquad& s, const audiolib::BiquadCoeffs& c, int32_t x) -> int32_t {
        // Q31 signal, Q31 coeffs → Q62 acc
        int64_t acc = (int64_t)c.b0 * x + s.z1;
        s.z1 = (int64_t)c.b1 * x - (int64_t)c.a1 * (acc >> 31) + s.z2;
        s.z2 = (int64_t)c.b2 * x - (int64_t)c.a2 * (acc >> 31);
        int64_t y = acc >> 31;
        if (y > INT32_MAX) return INT32_MAX;
        if (y < INT32_MIN) return INT32_MIN;
        return (int32_t)y;
    };

    uint32_t outFrames = 0;
    uint32_t i = 0;

    // If we have a "last" from the previous frame, start with that
    if (rs.hasLast && inputSamples > 0) {
        int32_t l0 = rs.lastL;
        int32_t r0 = rs.lastR;
        int32_t l1 = input[0];
        int32_t r1 = input[1];

        // Continue processing with the old phase value
        while ((rs.phase >> 32) == 0) {
            uint32_t frac = (uint32_t)rs.phase;
            int32_t  l = lerp_q32(l0, l1, frac);
            int32_t  r = lerp_q32(r0, r1, frac);

            l = biquadProcess(rs.lpLeft, rs.g_lpCoeffs, l);
            r = biquadProcess(rs.lpRight, rs.g_lpCoeffs, r);

            output[outFrames * 2] = l;
            output[outFrames * 2 + 1] = r;
            ++outFrames;

            rs.phase += rs.phaseStep;
        }
        rs.phase -= (1ULL << 32);
        // i remains 0, we haven't used input[0] as "l0" yet!
    }

    // Rest of the frame as usual
    for (; i + 1 < inputSamples; ++i) {
        int32_t l0 = input[i * 2];
        int32_t r0 = input[i * 2 + 1];
        int32_t l1 = input[(i + 1) * 2];
        int32_t r1 = input[(i + 1) * 2 + 1];

        while ((rs.phase >> 32) == 0) {
            uint32_t frac = (uint32_t)rs.phase;
            int32_t  l = lerp_q32(l0, l1, frac);
            int32_t  r = lerp_q32(r0, r1, frac);

            l = biquadProcess(rs.lpLeft, rs.g_lpCoeffs, l);
            r = biquadProcess(rs.lpRight, rs.g_lpCoeffs, r);

            output[outFrames * 2] = l;
            output[outFrames * 2 + 1] = r;
            ++outFrames;

            rs.phase += rs.phaseStep;
        }
        rs.phase -= (1ULL << 32);
    }

    // Save last sample for next frame
    if (inputSamples > 0) {
        rs.lastL = input[(inputSamples - 1) * 2];
        rs.lastR = input[(inputSamples - 1) * 2 + 1];
        rs.hasLast = true;
    }

    return outFrames;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::cacheSamples() {

    if (m_f_firstCacheSamplesCall) {
        m_f_firstCacheSamplesCall = false;
        m_caSa.sourceWordsConsumed = 0;
        m_caSa.resampled = false;
    }
    bool     continueI2S = true;
    int32_t* sourceBuff = nullptr;
    size_t   sourceWords = 0;
    size_t   written = 0;

    //------------------------------------------------------------------------------------------------------------------------------------------------
    if (m_caSa.sourceWordsConsumed == 0 && !m_caSa.resampled) {
        if (m_output_sr && m_output_sr != m_i2s_items.sampleRate) {
            m_validSamples = resampleI2Soutput(m_resampler, m_outBuff.get(), m_validSamples, m_resamplesBuff.get()); // have new amount of samples
            m_caSa.resampled = true;
            sourceBuff = m_resamplesBuff.get();
        } else {
            sourceBuff = m_outBuff.get();
        }
    }
    //------------------------------------------------------------------------------------------------------------------------------------------------
    if (!sourceBuff) { sourceBuff = (m_output_sr && m_output_sr != m_i2s_items.sampleRate) ? m_resamplesBuff.get() : m_outBuff.get(); }
    sourceWords = (size_t)m_validSamples * 2; // always 2 channels

    //------------------------------------------------------------------------------------------------------
    // Decoder -> RingBuffer
    //------------------------------------------------------------------------------------------------------

    written = SamplesBuff.write(sourceBuff + m_caSa.sourceWordsConsumed, sourceWords - m_caSa.sourceWordsConsumed);
    m_caSa.sourceWordsConsumed += written;

    if (m_caSa.sourceWordsConsumed >= sourceWords) {
        m_caSa.sourceWordsConsumed = 0;
        m_validSamples = 0;
        m_caSa.resampled = false;
    }
    return;
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::playChunk() {
    if (SamplesBuff.bufferFilled() == 0) return; // nothing to do

    if (m_f_firstChunkCall) {
        // Allow one full DMA cycle after the previous stream's last write.
        // Unsigned subtraction also works across a callback counter wrap.
        if (m_dmaWritePending) {
            const uint32_t elapsed = m_dmaSentDesc.load(std::memory_order_relaxed) - m_dmaSentAtLastWrite;
            if (elapsed < m_i2s_chan_cfg.dma_desc_num) return;
            m_dmaWritePending = false;
        }
        m_f_firstChunkCall = false;
    }

    // --------------------------------- prepare Bluetooth -----------------------------------------
    if (settings.BT_SOURCE && settings.BT_DEV_NANE.valid() && settings.BT_DEV_NANE.strlen()) { // BT_SOURCE is true and has been named
        if (!bt_source.is_init()) {
            bool res = bt_source.init(settings.BT_DEV_NANE);
            if (res) {
                AUDIO_LOG_DEBUG("initialisize Bluetooth source, dev name: {}", settings.BT_DEV_NANE);
                setOutputSampleRate(Audio::SR_44100);
            } else {
                AUDIO_LOG_DEBUG("initialisize Bluetooth source failed");
                settings.BT_SOURCE = false;
                setOutputSampleRate(Audio::SR_ORIGIN);
            }
        }
    } else {
        if (!settings.BT_SOURCE && bt_source.is_init()) {
            bt_source.reset();
            AUDIO_LOG_DEBUG("deactivate Bluetooth source");
        }
    }
    // ----------------------------------------------------------------------------------------------

    if (m_dmaSentDesc.load(std::memory_order_relaxed) == m_dmaSentAtEnable) return; // no free buffer until the first one has been sent

    bool continueI2S = true;
    m_plCh.err = ESP_OK;

    constexpr uint32_t maxWaterMark = 90;
    while (SamplesBuff.bufferFilled()) {
        i2s_tuning_info_t info{};
        const esp_err_t   err = i2s_channel_tune_rate(m_i2s_tx_handle, nullptr, &info);
        if (err != ESP_OK) {
            AUDIO_LOG_ERROR("Cannot read I2S DMA water mark: {:X}", err);
            break;
        }
        if (info.water_mark >= maxWaterMark) break;

        //------------------------------------------------------------------------------------------------------
        // RingBuffer -> m_i2sWorkBuff
        //------------------------------------------------------------------------------------------------------
        size_t readWords = std::min(SamplesBuff.bufferFilled(), m_work_words);
        readWords &= ~static_cast<size_t>(1);
        if (readWords == 0) break;
        SamplesBuff.peek_words(m_i2sWorkBuff.get(), readWords);
        //-------------------------------------------------------------------------------------------------------
        // samples manipulation
        //-------------------------------------------------------------------------------------------------------
        audio_process_raw_samples(m_i2sWorkBuff.get(), readWords);

        if (settings.VU_LEVEL) calculateVUlevel(m_i2sWorkBuff.get(), readWords);
        if (settings.SPECTRUM) calculateSpectrum(m_i2sWorkBuff.get(), readWords);
        if (settings.IIR_FILTER) IIR_filter(m_i2sWorkBuff.get(), readWords);
        if (m_f_forceMono) stereo2mono(m_i2sWorkBuff.get(), readWords);
        if (settings.VOLUME_CONTROL) Gain(m_i2sWorkBuff.get(), readWords);
        if (settings.ANTI_AUTOMUTE) antiAutoMute(m_i2sWorkBuff.get(), readWords);
        if (bt_source.connected()) bt_source.getChunk(m_i2sWorkBuff.get(), readWords);

        audio_process_i2s(m_i2sWorkBuff.get(), (int32_t)readWords, &continueI2S);
        //--------------------------------------------------------------------------------------------------------
        // m_i2sWorkBuff -> I2S
        //--------------------------------------------------------------------------------------------------------

        size_t bytesConsumed = 0, wordsConsumed = 0;
        size_t validBytes = readWords * sizeof(int32_t);
        if (!continueI2S) memset(m_i2sWorkBuff.get(), 0, validBytes); // the application has the samples, silence paces the decoder
        m_plCh.err = i2s_channel_write(m_i2s_tx_handle, m_i2sWorkBuff.get(), validBytes, &bytesConsumed, 10);
        if (bytesConsumed > 0) {
            m_dmaSentAtLastWrite = m_dmaSentDesc.load(std::memory_order_relaxed);
            m_dmaWritePending = true;
        }
        wordsConsumed = continueI2S ? bytesConsumed / sizeof(int32_t) : readWords; // `bytesConsumed` is a multiple of 4, given that there are 4 bytes per sample

        if (wordsConsumed == 0) {
            AUDIO_LOG_DEBUG("i2s write err={:X} consumed={}", m_plCh.err, bytesConsumed);
            break;
        }

        if (wordsConsumed != readWords) { AUDIO_LOG_WARN("partial write: {} / {}", bytesConsumed, readWords * sizeof(int32_t)); }

        SamplesBuff.wordsConsumed(wordsConsumed);
        if (m_plCh.err != ESP_OK) break;
    }

    //------------------------------------------------------------------------------------------------------------------------------------------------

    if (m_plCh.err == ESP_ERR_INVALID_ARG) AUDIO_LOG_ERROR("NULL pointer or this handle is not tx handle");
    if (m_plCh.err == ESP_ERR_INVALID_STATE) AUDIO_LOG_ERROR("I2S is not ready to write");
    if (m_plCh.err == ESP_ERR_TIMEOUT) AUDIO_LOG_ERROR("Writing timeout, no writing event received from ISR within ticks_to_wait");

    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::loop() {

    get_info();
    if (m_f_restartRequested) {
        m_f_restartRequested = false;
        connecttohost(m_lastHost.get());
    }
    if (m_f_stopRequested) {
        m_f_stopRequested = false;
        stopSong();
    }
    if (!m_f_running) return;

    if (m_f_firstLoop) {
        m_f_firstLoop = false;
        memset(&m_lVar, 0, sizeof(m_lVar));
    }

    if (m_playlistFormat != FORMAT_M3U8) { // normal process
        switch (m_dataMode) {
            case AUDIO_LOCALFILE: processLocalFile(); break;
            case HTTP_RESPONSE_HEADER:
                if (!parseHttpResponseHeader()) {
                    if (m_f_timeout && m_lVar.count < 3) {
                        const char* retryHost = m_currentHost.valid() ? m_currentHost.get() : m_lastHost.get();
                        m_f_timeout = false;
                        m_lVar.count++;
                        m_f_running = true; // keep running
                        httpPrint(retryHost);
                    }
                } else {
                    m_lVar.count = 0;
                }
                break;
            case AUDIO_PLAYLISTINIT:
                if (!readPlayListData()) stopSong();
                break;
            case AUDIO_PLAYLISTDATA:
                if (m_playlistFormat == FORMAT_M3U) httpPrint(parsePlaylist_M3U().c_get());
                if (m_playlistFormat == FORMAT_PLS) httpPrint(parsePlaylist_PLS().c_get());
                if (m_playlistFormat == FORMAT_ASX) httpPrint(parsePlaylist_ASX().c_get());
                break;
            case AUDIO_DATA:
                if (isFile()) processWebFile();
                if (isStream()) processWebStream();
                break;
        }
    } else { // m3u8 datastream only
        ps_ptr<char> host;
        switch (m_dataMode) {
            case HTTP_RESPONSE_HEADER:
                if (!parseHttpResponseHeader()) {
                    if (m_lVar.count < 3) {
                        m_lVar.count++;
                        m_f_running = true; // keep running
                        httpPrint(m_lastHost.get());
                    } else {
                        stopSong();
                    }
                } else {
                    m_lVar.count = 0;
                    m_f_firstCall = true; // read ID3 header in processWebStreamHLS/TS()
                }
                break;
            case AUDIO_PLAYLISTINIT:
                if (readPlayListData()) {
                    m_lVar.pl_errors = 0;
                    break;
                } else if (++m_lVar.pl_errors == 3) { // asking again and again would not end
                    AUDIO_LOG_ERROR("the playlist could not be read");
                    stopSong();
                    break;
                } else { // readPlayListData == false means connect to m3u8 URL
                    httpPrint(m_m3u8_host.get());
                    m_dataMode = HTTP_RESPONSE_HEADER; // we have a new playlist now
                    break;
                }
            case AUDIO_PLAYLISTDATA:
                host = parsePlaylist_M3U8();
                if (!m_f_running) break; // the playlist was refused
                if (host.valid()) {      // host contains the next playlist URL
                    httpPrint(host.get());
                    m_dataMode = HTTP_RESPONSE_HEADER;
                } else { // host == NULL means connect to m3u8 URL
                    if (m_lVar.no_host_timer && millis() - m_lVar.no_host_timer < 10000) {
                        // AUDIO_LOG_DEBUG("wait");
                        break;
                    }
                    if (m_f_stream) m_lVar.no_host_timer = millis() | 1; // time of this request, 0 = none yet
                    httpPrint(m_m3u8_host.get());
                    m_dataMode = HTTP_RESPONSE_HEADER; // we have a new playlist now
                }
                break;
            case AUDIO_DATA:
                if (m_f_ts) {
                    processWebStreamTS(); // aac, mp3 or aacp with ts packets
                } else {
                    processWebStreamHLS(); // aac, mp3 or aacp normal stream
                }
                if (m_f_continue) { // at this point m_f_continue is true, means processWebStream() needs more data
                    m_dataMode = AUDIO_PLAYLISTDATA;
                    m_f_continue = false;
                }
                break;
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// Reads the rest of a gzip playlist body (the bytes read ahead are in rb), inflates it into out. Chunked bodies and bodies of
// unknown length are read to their end; the gzip member is: 10 byte header (+ optional fields), deflate data, CRC32, ISIZE.
bool Audio::inflateGzipBody(ps_ptr<char>& rb, size_t& rbLen, size_t& rbPos, size_t plSize, uint32_t& ctl, ps_ptr<char>& out, size_t& outLen) {
#if AUDIO_HAS_TINFL
    const size_t    gzCap = 192 * 1024;       // compressed
    const size_t    outCap = 1024 * 1024;     // inflated
    ps_ptr<uint8_t> gz;
    size_t          have = 0;
    int32_t         chunkLen = 0;
    uint16_t        readedBytes = 0;
    const bool      f_toEnd = !m_f_chunked && !m_audioFileSize; // no length: read while data keeps arriving
    uint32_t        t = millis();

    gz.alloc(gzCap, "plGzip");
    if (!gz.valid()) return false;
    if (m_f_chunked && plSize == 0) return false;
    while (true) {
        while (rbPos < rbLen) { // bytes already read
            if (have == gzCap) return false;
            gz[have++] = static_cast<uint8_t>(rb[rbPos++]);
            ctl++;
            t = millis();
        }
        if (!f_toEnd && ctl >= plSize) {
            if (m_f_chunked) {
                chunkLen = getChunkSize(&readedBytes); // the next chunk's size, 0 = the end
                while (chunkLen < 0) {
                    if (millis() - t > 3000) return false;
                    vTaskDelay(2 / portTICK_PERIOD_MS);
                    chunkLen = getChunkSize(&readedBytes);
                }
                if (chunkLen > 0) {
                    plSize += chunkLen;
                    continue;
                }
            }
            break;
        }
        size_t want = 4096;
        if (!f_toEnd && plSize - ctl < want) want = plSize - ctl;
        int32_t n = audioFileRead(reinterpret_cast<uint8_t*>(rb.get()), want);
        if (n > 0) {
            rbLen = n;
            rbPos = 0;
            t = millis();
            continue;
        }
        if (millis() - t > (f_toEnd ? 400 : 3000)) {
            if (f_toEnd && have) break; // the end of a body of unknown length
            return false;
        }
        vTaskDelay(2 / portTICK_PERIOD_MS);
    }
    // the gzip member
    if (have < 18 || gz[0] != 0x1f || gz[1] != 0x8b || gz[2] != 8) return false;
    uint8_t  flg = gz[3];
    size_t   pos = 10;
    if (flg & 4) { // FEXTRA
        if (pos + 2 > have) return false;
        pos += 2 + (gz[pos] | gz[pos + 1] << 8);
    }
    if (flg & 8) { // FNAME
        while (pos < have && gz[pos]) pos++;
        pos++;
    }
    if (flg & 16) { // FCOMMENT
        while (pos < have && gz[pos]) pos++;
        pos++;
    }
    if (flg & 2) pos += 2; // FHCRC
    if (pos + 8 > have) return false;
    uint32_t isize = gz[have - 4] | gz[have - 3] << 8 | gz[have - 2] << 16 | static_cast<uint32_t>(gz[have - 1]) << 24; // inflated size
    // zip bomb guard: ISIZE comes from the server. The output never exceeds outCap (the inflate stops at the buffer end, and fails),
    // the input never exceeds gzCap, and a ratio beyond 100:1 is not a playlist (real ones: about 10:1).
    if (isize == 0 || isize > outCap || isize / 100 > have) {
        AUDIO_LOG_WARN("gzip playlist of {} bytes inflates to {}: refused", have, isize);
        return false;
    }
    out.alloc(isize + 1, "plInflated");
    if (!out.valid()) return false;
    size_t n = tinfl_decompress_mem_to_mem(out.get(), isize, gz.get() + pos, have - pos - 8, 0); // raw deflate, no zlib header
    if (n != isize) {
        AUDIO_LOG_WARN("gzip playlist: inflate failed");
        return false;
    }
    out[isize] = '\0';
    outLen = isize;
    info(*this, Audio::evt_info, "gzip playlist: {} bytes inflated to {}", have, isize);
    return true;
#else
    (void)rb; (void)rbLen; (void)rbPos; (void)plSize; (void)ctl; (void)out; (void)outLen;
    AUDIO_LOG_WARN("gzip playlist, but this build has no inflate");
    return false;
#endif
}

bool Audio::readPlayListData() {

    int32_t      chunkLen = 0;
    uint16_t     readedBytes = 0;
    uint16_t     count = 0;
    ps_ptr<char> pl;
    uint32_t     ctl = 0;
    size_t       plSize = 0;
    uint32_t     t = millis();
    ps_ptr<char> rb;                            // read buffer, the connection is read in blocks
    size_t       rbLen = 0;                     // bytes in rb
    size_t       rbPos = 0;                     // next byte in rb
    int32_t      firstSeg = -1;                 // index in m_playlistContent of the first #EXTINF
    int32_t      lastSeg[4] = {-1, -1, -1, -1}; // index in m_playlistContent of the latest #EXTINF lines, newest last
    bool         f_lastPlayedFound = false;
    const size_t rbSize = 4096;
    ps_ptr<char> inflated;      // a gzip playlist: the inflated text, read line by line from memory
    size_t       infLen = 0;    // bytes in inflated (0 = the playlist is read from the connection)
    size_t       infPos = 0;    // next byte of inflated
    const bool   f_gz = m_f_contentGzip; // the response said Content-Encoding: gzip

    // next byte of the playlist, -1 if none arrives in time. Never reads beyond the content length or the current chunk.
    auto nextByte = [&]() -> int {
        if (infLen) return infPos < infLen ? static_cast<uint8_t>(inflated[infPos++]) : -1;
        while (rbPos == rbLen) {
            size_t want = rbSize;
            if (plSize && plSize - ctl < want) want = plSize - ctl;
            int32_t n = audioFileRead(reinterpret_cast<uint8_t*>(rb.get()), want);
            if (n > 0) {
                rbLen = n;
                rbPos = 0;
                break;
            }
            if (millis() - t > 2000) return -1;
            vTaskDelay(2 / portTICK_PERIOD_MS);
        }
        return static_cast<uint8_t>(rb[rbPos++]);
    };

    // is this playlist line the segment that was played last? (m_playlistBuff holds its complete URL)
    auto isLastPlayed = [&](ps_ptr<char>& line) -> bool {
        size_t l = line.strlen();
        size_t n = m_playlistBuff.strlen();
        if (l == 0 || l > n) return false;
        if (strcmp(m_playlistBuff.get() + n - l, line.get()) != 0) return false;
        return l == n || line[0] == '/' || m_playlistBuff[n - l - 1] == '/';
    };

    auto detectTimeout = [&](uint32_t t, const char* l) -> bool {
        if (millis() - t > 2000) {
            AUDIO_LOG_WARN("Timeout while readPlayListData, {}", l);
            if (m_f_chunked) getChunkSize(0, true);
            return true;
        }
        return false;
    };

    if (m_dataMode != AUDIO_PLAYLISTINIT) {
        AUDIO_LOG_ERROR("wrong datamode {}", dataModeStr[m_dataMode]);
        goto exit;
    }

    t = millis();
    while (!m_client->available()) {
        vTaskDelay(2 / portTICK_PERIOD_MS);
        if (detectTimeout(t, "!m_client->available")) goto exit;
    }

    if (m_f_chunked) {
        getChunkSize(0, true);
        chunkLen = getChunkSize(&readedBytes);
        if (chunkLen <= 0) {
            AUDIO_LOG_ERROR("chunked datatransfer but chunkLen is invalid");
            goto exit;
        }
        plSize = chunkLen; // chunkSize is known
    } else if (m_audioFileSize) {
        plSize = m_audioFileSize; // fileSize is known
    } else {
        plSize = m_client->available(); // only avBytes is known
    }

    pl.alloc(2048, "pl");
    rb.alloc(rbSize, "plReadBuff");
    // delete all memory in m_playlistContent
    m_playlistContent.clear();

    // Some servers send gzip although the request says identity (HLS playlists of ARD, WDR, RTP ...). It is not asked for: the
    // Content-Encoding header of the response decides. The whole body is read, inflated with the chip's ROM inflate, and the
    // lines are then read from the inflated text.
    {
        if (f_gz) {
            if (!inflateGzipBody(rb, rbLen, rbPos, plSize, ctl, inflated, infLen)) {
                AUDIO_LOG_WARN("gzip playlist could not be read");
                goto exit;
            }
            plSize = infLen; // the inflated text is the playlist now
            ctl = 0;
            infPos = 0;
        }
    }

    t = millis();
    while (true) { // outer while
        if (detectTimeout(t, "outer while")) goto exit;
        pl[0] = '\0'; // playlistLine; every exit of the loops below terminates it

        while (true) { // inner while
            if (detectTimeout(t, "inner while")) goto exit;
            uint16_t pos = 0;
            while (true) { // super inner while :-))
                if (detectTimeout(t, "super inner while")) goto exit;

                if (ctl == plSize) break;
                if (plSize == 0 && rbPos == rbLen && m_client->available() == 0) { // have no contentlength and no chunklen
                    pl[pos] = '\0';
                    break;
                }
                int b = nextByte();
                if (b < 0) {
                    detectTimeout(t, "no data");
                    goto exit;
                }
                pl[pos] = b;
                ctl++;
                if (pl[pos] == '\n') {
                    pl[pos] = '\0';
                    pos++;
                    break;
                }
                if (pl[pos] == '\r') {
                    pl[pos] = '\0';
                    pos++;
                    continue;
                }
                pos++;
                if (pos == 2044) {
                    pos--;
                    continue;
                }
                if (ctl == plSize) {
                    pl[pos] = '\0';
                    break;
                }
            }
            if (pos) {
                pl[pos] = '\0';
                break;
            }
            if (ctl == plSize) break;
        } // inner while
        AUDIO_LOG_DEBUG("PL: {}", pl.c_get());
        if (pl.starts_with_icase("<!DOCTYPE")) {
            AUDIO_LOG_WARN("url is a webpage!");
            goto exit;
        }
        if (pl.starts_with_icase("<html")) {
            AUDIO_LOG_WARN("url is a webpage!");
            goto exit;
        }

        //--------------------------------------------------------------------------------------------------------------
        if (pl.starts_with_icase("#EXT-X-SERVER-CONTROL")) {
            /* The parameter "?_HLS_skip=YES" is an HLS delivery directive that allows a client to request a playlist delta update from the server in order to optimise data transmission.
               Functionality: The server replaces outdated media segments that lie beyond the "skip boundary" with an #EXT-X-SKIP tag, rather than resending the entire playlist content.
               Prerequisites: The playlist must contain an #EXT-X-SERVER-CONTROL tag with the CAN-SKIP-UNTIL attribute and must not be an #EXT-X-ENDLIST tag (i.e. a live stream).
               Effect: This drastically reduces the size of the playlist file and speeds up parsing, which is particularly critical for low-latency HLS with short segments and large DVR windows
               in order to save bandwidth and avoid playback disruptions.
            */
            if (m_playlistFormat == FORMAT_M3U8) {
                if (!m_m3u8_host.ends_with("HLS_skip=YES")) {
                    AUDIO_LOG_DEBUG("#EXT-X-SERVER-CONTROL found");
                    m_m3u8_host.append("?_HLS_skip=YES");
                    m_client->stop();
                    httpPrint(m_m3u8_host.c_get());
                    return true;
                }
            }
        }
        //--------------------------------------------------------------------------------------------------------------

        // AUDIO_LOG_INFO("current playlist line: {}", pl.get());
        if (pl.size() > 0) m_playlistContent.emplace_back(pl);
        // A live playlist can list hours of segments. Once a segment of it has been played, the entries before that segment are not
        // needed any more: drop them while reading, so that a reload does not have to keep and process the whole list every time.
        // If the segment is not in the playlist any more, the latest entries remain.
        if (m_playlistFormat == FORMAT_M3U8 && m_playlistBuff.valid() && !f_lastPlayedFound) {
            if (pl.starts_with("#EXTINF:")) {
                int32_t idx = m_playlistContent.size() - 1;
                if (firstSeg < 0) firstSeg = idx;
                if (lastSeg[0] > firstSeg) { // keep the latest entries only
                    int32_t n = lastSeg[0] - firstSeg;
                    m_playlistContent.erase(m_playlistContent.begin() + firstSeg, m_playlistContent.begin() + lastSeg[0]);
                    for (int32_t& k : lastSeg) k -= n;
                    idx -= n;
                }
                lastSeg[0] = lastSeg[1];
                lastSeg[1] = lastSeg[2];
                lastSeg[2] = lastSeg[3];
                lastSeg[3] = idx;
            } else if (firstSeg >= 0 && pl[0] != '#' && isLastPlayed(pl)) {
                m_playlistContent.erase(m_playlistContent.begin() + firstSeg, m_playlistContent.begin() + lastSeg[3]);
                f_lastPlayedFound = true;
            }
        }

        // termination conditions
        // 1. The http response header returns a value for contentLength -> read chars until contentLength is reached
        // 2. no contentLength, but Transfer-Encoding:chunked -> compute chunksize and read until chunksize is reached
        // 3. no chunksize and no contentlengt, but Connection: close -> read all available chars
        if (ctl == plSize) {
            if (m_f_chunked && !f_gz) {
                chunkLen = getChunkSize(&readedBytes); // expected: "\r\n\0\r\n\r\n" if ready
                while (chunkLen < 0) {                 // the next chunk size has not arrived yet, an incomplete playlist must not be used
                    if (detectTimeout(t, "chunk size")) goto exit;
                    vTaskDelay(2 / portTICK_PERIOD_MS);
                    chunkLen = getChunkSize(&readedBytes);
                }
                if (chunkLen > 0) {
                    plSize += chunkLen;
                    continue; // next round
                }
            }
            break;
        }
    } // outer while

    m_dataMode = AUDIO_PLAYLISTDATA;
    return true;

exit:
    m_playlistContent.clear();
    m_playlistContent.shrink_to_fit();
    getChunkSize(0, true);
    m_client->stop(); // the rest of the playlist may still be on its way, the next response must not be read behind it
    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
ps_ptr<char> Audio::parsePlaylist_M3U() {

    /*
        #EXTM3U
        #EXTINF:-1,DONAU 3 FM
        https://edge64.streamonkey.net/donau3fm-live/stream/aacp?aggregator=smk-m3u-aac
    or
        #EXTM3U
        #EXTINF:0,antenne 1
        https://streams.antenne1.de/a1stg/mp3-128/m3u/
    or
        https://dispatcher.rndfnk.com/br/br1/franken/mp3/mid
    or
        http://user:password@server.com:8080/live/stream1.ts

    */

    bool         isM3U = false;
    ps_ptr<char> host = {};

    size_t lines = m_playlistContent.size();

    // for (size_t i = 0; i < lines; i++) { AUDIO_LOG_INFO("M3U Line {}; {}", i, m_playlistContent[i]); }

    for (size_t i = 0; i < lines; i++) {
        if (m_playlistContent[i].contains("#EXTM3U")) {
            isM3U = true;
            continue;
        }
        if (isM3U) {
            if (m_playlistContent[i].contains("#EXTINF:")) {
                int16_t pos = m_playlistContent[i].index_of(","); // Comma in this line?
                if (pos > 0) {
                    // Show artist and title if present in metadata
                    info(*this, Audio::evt_id3data, "{}", m_playlistContent[i].substr(pos + 1));
                }
            }
            if (m_playlistContent[i].starts_with("#")) { // Commentline?
                continue;
            }
        }
        if (m_playlistContent[i].index_of("http") >= 0) {
            host = m_playlistContent[i];
            host.trim();
            return host;
        }
    }
    return {};
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
ps_ptr<char> Audio::parsePlaylist_PLS() {
    /*
        [playlist]
        NumberOfEntries=2
        Version=2

        File1=D:\Eigene Musik\album.flac
        Title1=Local Album
        Length1=3487

        File2=http://streamexample.com:80
        Title2=My Favorite Online Radio
        Length1=-1
    */

    struct ASXEntry {
        ps_ptr<char> title;
        ps_ptr<char> file;
        ps_ptr<char> length;
        uint16_t     sequenceNr;
    };
    std::deque<ASXEntry> entries;
    bool                 isPLS = false;

    uint16_t lines = m_playlistContent.size();

    for (int i = 0; i < lines; i++) { AUDIO_LOG_DEBUG("PLS Line {}: {}", i, m_playlistContent[i]); }

    auto sequenceNr_to_entryNr = [&](uint16_t sequenceNr) -> uint16_t {
        for (uint16_t i = 0; i < entries.size(); i++) {
            if (sequenceNr == entries[i].sequenceNr) return i;
        }
        entries.emplace_back();
        uint16_t s = entries.size() - 1;
        entries[s].sequenceNr = sequenceNr;
        return s;
    };

    for (int i = 0; i < lines; i++) {
        ps_ptr<char> seq_str = {};
        ps_ptr<char> seqPart = {};
        int32_t      seqNr = -1;
        int16_t      pos = -1;
        int16_t      entryNr = -1;

        if (m_playlistContent[i].contains("[playlist]")) {
            isPLS = true;
            continue;
        }
        if (isPLS) {
            if (m_playlistContent[i].starts_with_icase("File")) {
                pos = m_playlistContent[i].index_of("=");
                if (pos < 4) continue; // no '=' found, or line too short — skip this line safely
                seq_str = m_playlistContent[i].substr(4, pos - 4);
                seqNr = m_playlistContent[i].substr(4, pos - 4).to_int32();
                entryNr = sequenceNr_to_entryNr(seqNr);
                seqPart = m_playlistContent[i].substr(pos + 1);
                entries[entryNr].file = m_playlistContent[i].substr(pos + 1);
                continue;
            }
            if (m_playlistContent[i].starts_with_icase("Title")) {
                pos = m_playlistContent[i].index_of("=");
                seq_str = m_playlistContent[i].substr(5, pos - 5);
                seqNr = m_playlistContent[i].substr(5, pos - 5).to_int32();
                entryNr = sequenceNr_to_entryNr(seqNr);
                seqPart = m_playlistContent[i].substr(pos + 1);
                entries[entryNr].title = m_playlistContent[i].substr(pos + 1);
                continue;
            }
        }
    }

    for (int i = 0; i < entries.size(); i++) {
        ps_ptr<char> title = entries[i].title;
        ps_ptr<char> file = entries[i].file;

        if (file.valid()) {
            if (entries[i].title.valid()) info(*this, Audio::evt_name, "{}", entries[i].title);
            return entries[i].file;
        }
    }
    return {};
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
ps_ptr<char> Audio::parsePlaylist_ASX() { // Advanced Stream Redirector
    /*
        <asx version="3.0">
            <title>Meine Wiedergabeliste</title>
            <entry>
                <title>Lied 1</title>
                <author>Künstler 1</author>
                <ref href="http://example.com/stream1.wma" />
            </entry>
            <entry>
                <title>Lied 2</title>
                <author>Künstler 2</author>
                <ref href="http://example.com/stream2.wmv" />
            </entry>
        </asx>
    */

    struct ASXEntry {
        ps_ptr<char> title;
        ps_ptr<char> author;
        ps_ptr<char> url;
    };
    std::deque<ASXEntry> entries;
    bool                 inASX = false;
    bool                 inEntry = false;
    uint16_t             lines = m_playlistContent.size();

    for (int i = 0; i < lines; i++) {
        auto& line = m_playlistContent[i];
        if (line.index_of_icase("<asx") >= 0) {
            inASX = true;
            continue;
        }

        if (line.index_of_icase("</asx") >= 0) {
            inASX = false;
            break;
        }

        if (!inASX) continue;

        if (line.index_of_icase("<entry") >= 0) {
            entries.emplace_back();
            inEntry = true;
            continue;
        }

        if (line.index_of_icase("</entry") >= 0) {
            inEntry = false;
            continue;
        }

        if (!inEntry) continue;

        if (line.index_of_icase("<title") >= 0) {
            int begin = line.index_of(">") + 1;
            int len = line.last_index_of("<") - begin;
            if (len > 0) entries.back().title = line.substr(begin, len);
        }

        if (line.index_of_icase("<author") >= 0) {
            int begin = line.index_of_icase("<author") + 8;
            int len = line.index_of_icase("</author") - begin;
            if (len > 0) entries.back().author = line.substr(begin, len);
        }

        if (line.index_of_icase("<ref") >= 0) {
            int begin = line.index_of("\"") + 1;
            int len = line.last_index_of("\"") - begin;
            if (len > 0) entries.back().url = line.substr(begin, len);
        }
    }

    for (int i = 0; i < entries.size(); i++) {
        AUDIO_LOG_INFO("title: {}", entries[i].title);
        AUDIO_LOG_INFO("author: {}", entries[i].author);
        AUDIO_LOG_INFO("url: {}", entries[i].url);
    }

    for (int i = 0; i < entries.size(); i++) {
        if (entries[i].url.valid()) {
            info(*this, Audio::evt_name, "{}", entries[i].title);
            return entries[i].url;
        }
    }
    return {};
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
uint16_t Audio::accomplish_m3u8_url() {

    for (uint16_t i = 0; i < m_linesWithURL.size(); i++) {

        ps_ptr<char> tmp;

        if (!m_linesWithURL[i].starts_with("http")) { //  playlist:   http://station.com/aaa/bbb/xxx.m3u8
                                                      //  chunklist:  http://station.com/aaa/bbb/ddd.aac
                                                      //  result:     http://station.com/aaa/bbb/ddd.aac
            tmp = m_m3u8_host;
            if (m_linesWithURL[i].starts_with("//")) { //  playlist:   https://station.com/aaa/bbb/xxx.m3u8
                                                       //  chunklist:  //cdn.station.com/ccc/ddd.aac
                                                       //  result:     https://cdn.station.com/ccc/ddd.aac
                int idx = tmp.index_of(':');
                tmp[idx + 1] = '\0';
                tmp.append(m_linesWithURL[i].get());
                m_linesWithURL[i].clone_from(tmp);
                continue;
            }
            if (m_linesWithURL[i][0] != '/') { //  playlist:   http://station.com/aaa/bbb/xxx.m3u8  // tmp
                                               //  chunklist:  ddd.aac                              // m_linesWithURL[i]
                                               //  result:     http://station.com/aaa/bbb/ddd.aac   // m_linesWithURL[i]
                int idx = tmp.last_index_of('/');
                tmp[idx + 1] = '\0';
                tmp.append(m_linesWithURL[i].get());
                m_linesWithURL[i].clone_from(tmp);
                continue;
            } else { //  playlist:   http://station.com/aaa/bbb/xxx.m3u8
                     //  chunklist:  /aaa/bbb/ddd.aac
                     //  result:     http://station.com/aaa/bbb/ddd.aac
                int idx = tmp.index_of('/', 8);
                tmp[idx] = '\0';
                tmp.append(m_linesWithURL[i].get());
                m_linesWithURL[i].clone_from(tmp);
                continue;
            }
        } else { /* nothing todo*/
            continue;
        }
    }
    // for(uint16_t i = 0; i < m_linesWithURL.size(); i++) m_linesWithURL[i].println();
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int16_t Audio::prepare_first_m3u8_url(ps_ptr<char>& playlistBuff) {
    // in m_lineswithURL, searches for the first new URL through the recent URL.
    // URLs that have already been used are removed from the DEQUE
    // If all URLs are new, there is nothing to do and 0 is returned.
    // no new URL is found -1 returned
    int idx = -1;
    for (int i = 0; i < m_linesWithURL.size(); i++) {
        if (playlistBuff.equals(m_linesWithURL[i].get())) idx = i;
    }
    if (idx == -1) {
        AUDIO_LOG_DEBUG("nothing found, all entries are new");
        return 0;
    }
    if (idx == m_linesWithURL.size()) {
        AUDIO_LOG_DEBUG("only last entry found, nothing is new");
        return -1;
    }
    for (int j = 0; j < idx + 1; j++) { m_linesWithURL.pop_front(); }
    AUDIO_LOG_DEBUG("{} entries are known and removed", idx + 1);
    return idx + 1;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
ps_ptr<char> Audio::parsePlaylist_M3U8() {
    // example: audio chunks
    // #EXTM3U
    // #EXT-X-TARGETDURATION:10
    // #EXT-X-MEDIA-SEQUENCE:163374040
    // #EXT-X-DISCONTINUITY
    // #EXTINF:10,title="text=\"Spot Block End\" amgTrackId=\"9876543\"",artist=" ",url="length=\"00:00:00\""
    // http://n3fa-e2.revma.ihrhls.com/zc7729/63_sdtszizjcjbz02/main/163374038.aac
    // #EXTINF:10,title="text=\"Spot Block End\" amgTrackId=\"9876543\"",artist=" ",url="length=\"00:00:00\""
    // http://n3fa-e2.revma.ihrhls.com/zc7729/63_sdtszizjcjbz02/main/163374039.aac

    // #EXTM3U
    // #EXT-X-VERSION:3
    // #EXT-X-MEDIA-SEQUENCE:0
    // #EXT-X-TARGETDURATION:4
    // #EXTINF:3.997,90s90s - Rock
    // #EXT-X-PROGRAM-DATE-TIME:2025-08-17T14:08:21.088877044Z
    // https://hz71.streamabc.net/hls/d2gu4l4peavc72tgotd0/regc-90s90srock1436287-mp3-192-2191420/0.mp3
    // #EXTINF:3.997,90s90s - Rock
    // #EXT-X-PROGRAM-DATE-TIME:2025-08-17T14:08:24.088877044Z
    // https://hz71.streamabc.net/hls/d2gu4l4peavc72tgotd0/regc-90s90srock1436287-mp3-192-2191420/1.mp3
    // #EXTINF:3.997,90s90s - Rock
    // #EXT-X-PROGRAM-DATE-TIME:2025-08-17T14:08:28.088877044Z
    // https://hz71.streamabc.net/hls/d2gu4l4peavc72tgotd0/regc-90s90srock1436287-mp3-192-2191420/2.mp3
    // #EXTINF:3.997,90s90s - Rock
    // #EXT-X-PROGRAM-DATE-TIME:2025-08-17T14:08:32.088877044Z
    // https://hz71.streamabc.net/hls/d2gu4l4peavc72tgotd0/regc-90s90srock1436287-mp3-192-2191420/3.mp3

    if (!m_lastHost.valid()) {
        AUDIO_LOG_ERROR("m_lastHost is NULL");
        return {};
    } // guard

    uint32_t lines = m_playlistContent.size();
    bool     f_haveRedirection = false;
    bool     f_endList = false; // #EXT-X-ENDLIST: the playlist is complete (not live)

    if (lines) {
        bool addNextLine = false;
        m_linesWithURL.clear();
        m_linesWithEXTINF.clear();
        for (uint32_t i = 0; i < lines; i++) {
            // AUDIO_LOG_INFO("pl{} = {}", i, m_playlistContent[i].get());
            if (m_playlistContent[i].starts_with("#EXT-X-STREAM-INF:")) { f_haveRedirection = true; /*AUDIO_LOG_ERROR("we have a redirection");*/ }
            if (m_playlistContent[i].starts_with("#EXT-X-ENDLIST")) f_endList = true;
            if (m_playlistContent[i].starts_with("#EXT-X-MAP:")) { // fMP4 segments, their frames have no ADTS header
                AUDIO_LOG_ERROR("HLS with fMP4 segments (EXT-X-MAP) not supported");
                stopSong();
                return {};
            }
            if (addNextLine) {
                if (m_playlistContent[i].starts_with("#EXT-X-PROGRAM-DATE-TIME:")) continue; // skip this line
                addNextLine = false;
                // size_t len = strlen(linesWithSeqNr[idx].get()) + strlen(m_playlistContent[i].get()) + 1;
                m_linesWithURL.emplace_back(m_playlistContent[i]);
            }
            if (m_playlistContent[i].starts_with("#EXTINF:")) {
                m_linesWithEXTINF.emplace_back(m_playlistContent[i]);
                addNextLine = true;
            }
        }
        if (!f_haveRedirection) {
            accomplish_m3u8_url();
            if (prepare_first_m3u8_url(m_playlistBuff) == 0 && !f_endList) {
                // No segment of this live playlist has been played yet: start near the live edge, not at the oldest segment.
                // A playlist with a long time-shift window (e.g. 3 hours) would otherwise play hours behind live.
                // Keep at least three segments (RFC 8216 6.3.3) and at least 30 seconds, so the buffer gets a head start.
                size_t keep = 0;
                float  seconds = 0;
                if (m_linesWithEXTINF.size() == m_linesWithURL.size()) {
                    for (size_t i = m_linesWithEXTINF.size(); i > 0 && (keep < 3 || seconds < 30.0f); i--) {
                        seconds += strtof(m_linesWithEXTINF[i - 1].get() + 8, nullptr); // "#EXTINF:<duration>,"
                        keep++;
                    }
                } else {
                    keep = m_linesWithURL.size(); // the durations cannot be matched: keep everything
                }
                while (m_linesWithURL.size() > keep) m_linesWithURL.pop_front();
                if (m_linesWithEXTINF.size() > m_linesWithURL.size()) m_linesWithEXTINF.erase(m_linesWithEXTINF.begin(), m_linesWithEXTINF.end() - m_linesWithURL.size());
            }
            m_playlistContent.clear();
        }
    }

    for (int i = 0; i < m_linesWithURL.size(); i++) { /*AUDIO_LOG_INFO("{}", m_linesWithURL[i].get())*/
        ;
    }
    for (int i = 0; i < m_linesWithEXTINF.size(); i++) { /*AUDIO_LOG_INFO("{}", m_linesWithEXTINF[i].get());*/
        showstreamtitle(m_linesWithEXTINF[i].get());
    }

    if (f_haveRedirection) {
        m_m3u8_host = m3u8redirection(&m_m3u8Codec);
        m_playlistContent.clear();
        return {};
    }

    if (m_codec == CODEC_NONE) {
        m_codec = CODEC_AAC;
        if (m_m3u8Codec == CODEC_MP3) m_codec = CODEC_MP3;
    } // if we have no redirection
      //----------------------------------------------------------------------------------------------------------------------------------------------------

    if (m_linesWithURL.size() > 0) {
        ps_ptr<char> playlistBuff;
        if (m_linesWithURL[0].valid()) {
            playlistBuff = m_linesWithURL[0];
            m_linesWithURL.pop_front();
            m_linesWithURL.shrink_to_fit();
        }
        AUDIO_LOG_DEBUG("now playing {}", playlistBuff.get());
        if (playlistBuff.ends_with("ts")) m_f_ts = true;
        if (playlistBuff.contains(".ts?") > 0) m_f_ts = true;
        m_playlistBuff = playlistBuff;
        return playlistBuff;
    }
    return {};
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

ps_ptr<char> Audio::m3u8redirection(uint8_t* codec) {
    // example: redirection
    // #EXTM3U
    // #EXT-X-STREAM-INF:BANDWIDTH=117500,AVERAGE-BANDWIDTH=117000,CODECS="mp4a.40.2"
    // 112/playlist.m3u8?hlssid=7562d0e101b84aeea0fa35f8b963a174
    // #EXT-X-STREAM-INF:BANDWIDTH=69500,AVERAGE-BANDWIDTH=69000,CODECS="mp4a.40.5"
    // 64/playlist.m3u8?hlssid=7562d0e101b84aeea0fa35f8b963a174
    // #EXT-X-STREAM-INF:BANDWIDTH=37500,AVERAGE-BANDWIDTH=37000,CODECS="mp4a.40.29"
    // 32/playlist.m3u8?hlssid=7562d0e101b84aeea0fa35f8b963a174

    if (!m_lastHost.valid()) {
        AUDIO_LOG_ERROR("m_lastHost is empty");
        return {};
    } // guard
    const char codecString[9][11] = {
        "mp4a.40.34", // mp3 stream
        "mp4a.40.01", // AAC Main
        "mp4a.40.2",  // MPEG-4 AAC LC
        "mp4a.40.02", // MPEG-4 AAC LC, leading 0 for Aud-OTI compatibility
        "mp4a.40.29", // MPEG-4 HE-AAC v2 (AAC LC + SBR + PS)
        "mp4a.40.42", // xHE-AAC
        "mp4a.40.5",  // MPEG-4 HE-AAC v1 (AAC LC + SBR)
        "mp4a.40.05", // MPEG-4 HE-AAC v1 (AAC LC + SBR), leading 0 for Aud-OTI compatibility
        "mp4a.67",    // MPEG-2 AAC LC
    };

    uint16_t choosenLine = 0;
    uint16_t plcSize = m_playlistContent.size();
    int8_t   cS = 100;

    for (uint16_t i = 0; i < plcSize; i++) { // looking for lowest codeString
        if (m_playlistContent[i].contains("CODECS=\"mp4a")) {
            for (uint8_t j = 0; j < 9; j++) {
                if (m_playlistContent[i].contains(codecString[j])) {
                    if (j < cS) {
                        cS = j;
                        choosenLine = i;
                    }
                }
            }
        }
    }
    if (cS == 0)
        *codec = CODEC_MP3;
    else if (cS < 100)
        *codec = CODEC_AAC;

    if (cS == 100) {                             // "mp4a.xx.xx" not found
        *codec = CODEC_AAC;                      // assume AAC
        for (uint16_t i = 0; i < plcSize; i++) { // we have no codeString, looking for "http"
            if (m_playlistContent[i].contains("#EXT-X-STREAM-INF")) { choosenLine = i; }
        }
    }

    choosenLine++; // next line is the redirection url

    ps_ptr<char> result;
    ps_ptr<char> line;
    line.clone_from(m_playlistContent[choosenLine]);

    if (line.starts_with("../")) {
        // ../../2093120-b/RISMI/stream01/streamPlaylist.m3u8
        while (line.starts_with("../")) { line.remove_prefix("../"); }
        result.clone_from(m_currentHost);
        int idx = result.last_index_of('/');
        if (idx > 0 && (size_t)idx != result.strlen() - 1) result.truncate_at((size_t)idx + 1);
        result.append(line.get());
    } else if (!line.starts_with_icase("http")) {

        // http://arcast.com.ar:1935/radio/radionar.stream/playlist.m3u8               m_lastHost
        // chunklist_w789468022.m3u8                                                   line
        // http://arcast.com.ar:1935/radio/radionar.stream/chunklist_w789468022.m3u8   --> result

        result.clone_from(m_currentHost);
        int pos = m_currentHost.last_index_of('/');
        if (pos > 0) {
            result.truncate_at((size_t)pos + 1);
            result.append(line.get());
        }
    } else {
        result.clone_from(line);
    }

    return result; // it's a redirection, a new m3u8 playlist
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
/*

                              m_audioFilePosition
                                      |
    |-------------------------------- ▼ -----------------------------------------------------------------------------------|
    |                                                                                                                      |
    |<------------------------------------------------- m_audioFileSize -------------------------------------------------->|
    |        m_audioDataStart                                                                                              |
    |               |                                                                                                      |
    |               ▼                                                                                                      |
    |               |<--------------------------------- m_audioDataSize ------------------------------------->|            |
    ▼               ▼                                                                                         ▼            ▼
    +——————————————————————————————————————————————————————————————————————————————————————————————————————————————————————+
    | audio header  |                           audio data block                                              | other data |
    +——————————————————————————————————————————————————————————————————————————————————————————————————————————————————————+
                    ▲                                                                                         ▲
                    |--------------------------------------- ▲ -----------------------------------------------|
                                                             |
                                                      m_audioDataReadPtr


    m_audioFilePosition is the position of the read/write pointer within the entire file
    m_audioFileSize contains the total length of the file
    m_audioDataStart is the start of the audio block; it is also the size of the audio header
    m_audioDataSize contains the length of the audio block
    m_audioDataReadPtr is the read pointer within the audio block
*/
void Audio::processLocalFile() {
    if (!(m_audiofile && m_f_running && m_dataMode == AUDIO_LOCALFILE)) return; // guard

    m_prlf.availableBytes = 0;
    m_prlf.bytesAddedToBuffer = 0;

    if (m_f_firstCall) { // runs only one time per connection, prepare for start
        m_f_firstCall = false;
        m_f_stream = false;
        m_prlf.audioHeaderFound = false;
        m_prlf.newFilePos = 0;
        m_prlf.ctime = millis();
        m_audioFilePosition = 0;
        m_audioDataSize = 0;
        m_audioDataStart = 0;
        m_f_allDataReceived = false;
        m_prlf.timeout = 8000; // ms
    }

    if (m_resumeFilePos >= 0) { // we have a resume file position
        m_prlf.newFilePos = newInBuffStart(m_resumeFilePos);
        if (m_prlf.newFilePos < 0)
            AUDIO_LOG_WARN("skip to new position was not successful");
        else
            m_f_haveNewFilePos = true;
        m_resumeFilePos = -1;
        m_f_allDataReceived = false;
        return;
    }

    m_prlf.availableBytes = std::min(InBuff.writeSpace(), (size_t)(m_audioFileSize - m_audioFilePosition));
    m_prlf.bytesAddedToBuffer = audioFileRead(InBuff.getWritePtr(), std::min(m_prlf.availableBytes, (uint32_t)UINT16_MAX));
    if (m_prlf.bytesAddedToBuffer > 0) { InBuff.bytesWritten(m_prlf.bytesAddedToBuffer); }
    if (m_audioDataSize && m_audioFilePosition >= m_audioDataSize) {
        if (!m_f_allDataReceived) m_f_allDataReceived = true;
    }
    if (!m_audioDataSize && m_audioFilePosition == m_audioFileSize) {
        if (!m_f_allDataReceived) m_f_allDataReceived = true;
    }
    // AUDIO_LOG_DEBUG("m_audioFilePosition {} >= m_audioDataSize {}, m_f_allDataReceived {}", m_audioFilePosition, m_audioDataSize, m_f_allDataReceived);

    if (!m_decoder && InBuff.bufferFilled() > 127) {
        if (!initializeDecoder()) return;
        m_prlf.maxFrameSize = InBuff.getMaxBlockSize();
    }

    if (!m_f_stream) {
        if (m_controlCounter != 100) {
            if (m_f_ogg) { m_controlCounter = 100; }
            if ((millis() - m_prlf.ctime) > m_prlf.timeout) {
                AUDIO_LOG_ERROR("audioHeader reading timeout");
                m_f_running = false;
                goto exit;
            }
            if (InBuff.bufferFilled() > m_prlf.maxFrameSize || (InBuff.bufferFilled() == m_audioFileSize) || m_f_allDataReceived) { // at least one complete frame or the file is smaller
                InBuff.bytesWasRead(readAudioHeader(InBuff.readSpace()));
            }
            if (m_controlCounter == 100) {
                if (m_audioDataStart > 0) { m_prlf.audioHeaderFound = true; }
                if (!m_audioDataSize) m_audioDataSize = m_audioFileSize;
            }
            return;
        } else {
            m_f_stream = true;
            info(*this, Audio::evt_info, "stream ready");
        }
    }

    if (m_fileStartTime > 0 && m_nominal_bitrate) {
        if (getBitRate() > 0)
            setAudioPlayTime(m_fileStartTime);
        else
            info(*this, Audio::evt_info, "can't set audio play time directly");
        m_fileStartTime = -1;
    }

    // end of file reached? - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_eof) {                        // m_f_eof and m_f_ID3v1TagFound will be set in playAudioData()
        if (SamplesBuff.bufferFilled()) { // something to play before stopSong()
            playChunk();
            return;
        }
        if (settings.FILE_LOOP_COUNTER) {
            settings.FILE_LOOP_COUNTER--;
            m_f_eof = false;
            setAudioPlayTime(0);
            return;
        }
        if (m_f_ID3v1TagFound) {
            m_f_ID3v1TagFound = false;
            readID3V1Tag();
        }
    exit:
        ps_ptr<char> afn;                                       // audio file name
        if (m_audiofile) afn.assignf("{}", m_audiofile.name()); // store temporary the name
        m_audioCurrentTime = 0;
        m_resumeFilePos = -1;
        m_f_haveNewFilePos = false;
        m_codec = CODEC_NONE;
        stopSong();

        if (afn.valid()) { info(*this, Audio::evt_eof, "{}", afn.c_get()); }
        return;
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
void Audio::processWebStream() {
    if (m_dataMode != AUDIO_DATA) return; // guard
    uint16_t readedBytes = 0;

    m_pwst.availableBytes = 0; // available from stream
    m_pwst.f_clientIsConnected = m_client->connected();
    m_pwst.writeSpace = UINT16_MAX;

    // first call, set some values to default  - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_firstCall) { // runs only ont time per connection, prepare for start
        m_f_firstCall = false;
        m_f_stream = false;
        m_pwst.chunkSize = 0;
        m_metacount = m_metaint;
        m_f_allDataReceived = false;
        m_pwst.firstDataTime = 0;
        readMetadata(0, &readedBytes, true);
        getChunkSize(0, true);
        m_audioFilePosition = 0;
    }

    m_pwst.availableBytes = m_client->available(); // available from stream
    // chunked data tramsfer
    if (m_f_chunked && m_pwst.availableBytes) {
        if (m_pwst.chunkSize == 0) {
            int chunkLen = getChunkSize(&m_pwst.readedBytes);
            if (chunkLen == -1) { // need more data
                vTaskDelay(10 / portTICK_PERIOD_MS);
                return;
            }
            if (chunkLen == -100) { // error
                stopSong();
                return;
            }
            if (chunkLen == 0) { m_f_allDataReceived = true; }
            m_pwst.chunkSize = chunkLen;
            m_pwst.readedBytes = 0; // readedBytes is not a part of chunkSize
        }
        m_pwst.writeSpace = std::min(m_pwst.writeSpace, m_pwst.chunkSize);
    }

    // we have metadata  - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if ((m_metaint) && (m_metacount == 0)) {
        if (!m_pwst.availableBytes) return;
        readedBytes = 0;
        bool res = false;
        if (m_f_chunked) {
            res = readMetadata(std::min(m_pwst.availableBytes, m_pwst.chunkSize), &readedBytes);
        } else {
            res = readMetadata(m_pwst.availableBytes, &readedBytes);
        }
        m_pwst.readedBytes += readedBytes;
        if (m_f_chunked) m_pwst.chunkSize -= readedBytes; // reduce chunkSize by metadata length
        if (res == false) return;
        m_metacount = m_metaint;
        return;
    }
    if (m_metaint) m_pwst.writeSpace = std::min(m_pwst.writeSpace, m_metacount);

    // buffer fill routine - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_pwst.availableBytes) {
        m_pwst.writeSpace = std::min(m_pwst.writeSpace, (uint32_t)InBuff.writeSpace());
        int32_t bytesAddedToBuffer = audioFileRead(InBuff.getWritePtr(), std::min(m_pwst.writeSpace, (uint32_t)UINT16_MAX));

        if (bytesAddedToBuffer > 0) {
            m_pwst.writeSpace -= bytesAddedToBuffer;
            if (m_metaint) m_metacount -= bytesAddedToBuffer;
            if (m_f_chunked) m_pwst.chunkSize -= bytesAddedToBuffer;
            InBuff.bytesWritten(bytesAddedToBuffer);
            if (!m_pwst.firstDataTime) m_pwst.firstDataTime = millis() | 1;
        }
    }

    // if the buffer is often almost empty issue a warning - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_stream) {
        // the server closed the connection and everything has been read: nothing more will arrive (a TTS answer ends this way and is not a lost stream)
        const bool serverClosed = !m_pwst.f_clientIsConnected && !m_pwst.availableBytes && !m_f_tts;
        if (!m_f_allDataReceived) streamDetection(m_pwst.availableBytes, serverClosed);
        if (!m_pwst.f_clientIsConnected) {
            if (m_f_tts && !m_f_allDataReceived) m_f_allDataReceived = true;
        } // connection closed (OpenAi)
    }

    if (!m_decoder && InBuff.bufferFilled() > 127) {
        if (initializeDecoder())
            m_pwst.maxFrameSize = InBuff.getMaxBlockSize();
        else
            return;
    }

    // start audio decoding - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    // An Ogg stream needs only whole pages (see playAudioData()), so a slow one starts after OGG_STREAM_START_MS instead of
    // waiting for maxFrameSize (64 KB, about 80 s at 6 kbit/s); the time is the margin against late pages while it plays.
    bool oggStart = m_f_ogg && m_decoder && m_pwst.firstDataTime && millis() - m_pwst.firstDataTime >= settings.OGG_STREAM_START_MS;
    if (((InBuff.bufferFilled() > m_pwst.maxFrameSize) || (m_f_allDataReceived) || oggStart) && !m_f_stream) { // waiting for buffer filled
        info(*this, Audio::evt_info, "stream ready");
        m_f_stream = true; // ready to play the audio data
    }

    if (m_f_eof) {
        if (SamplesBuff.bufferFilled()) { // something to play before stopSong()
            playChunk();
            return;
        }
        stopSong();
        info(*this, Audio::evt_eof, "eof"); //"{}", m_lastHost);
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::processWebFile() {

    if (!m_lastHost.valid()) {
        AUDIO_LOG_ERROR("m_lastHost is empty");
        return;
    } // guard
    uint32_t availableBytes = 0;
    int32_t  bytesAddedToBuffer = 0;
    // m_pwf.f_clientIsConnected = m_client->connected();     // we are not connected

    if (m_f_firstCall) { // runs only ont time per connection, prepare for start
        m_f_firstCall = false;
        m_f_stream = false;
        m_controlCounter = 0;
        m_pwf.audioHeaderFound = false;
        m_pwf.newFilePos = 0;
        m_pwf.ctime = millis();
        m_audioFilePosition = 0;
        m_rangeEndPos = 0;
        m_audioDataSize = 0;
        m_audioDataStart = 0;
        m_f_allDataReceived = false;
        m_pwf.timeout = 8000; // ms
        if (!initializeDecoder()) return;
        m_pwf.maxFrameSize = InBuff.getMaxBlockSize(); // every frame is not bigger
    }

    if (m_resumeFilePos >= 0) { // we have a resume file position
        m_pwf.newFilePos = newInBuffStart(m_resumeFilePos);
        if (m_pwf.newFilePos < 0)
            AUDIO_LOG_WARN("skip to new position was not successful");
        else
            m_f_haveNewFilePos = true;
        m_resumeFilePos = -1;
        m_f_allDataReceived = false;
        return;
    }

    m_pwf.availableBytes = std::min(m_client->available(), (int)InBuff.writeSpace());
    m_pwf.bytesAddedToBuffer = audioFileRead(InBuff.getWritePtr(), std::min(m_pwf.availableBytes, (uint32_t)UINT16_MAX));
    if (m_pwf.bytesAddedToBuffer > 0) { InBuff.bytesWritten(m_pwf.bytesAddedToBuffer); }

    // AUDIO_LOG_ERROR("m_audioFilePosition {} >= m_audioDataSize {}, m_f_allDataReceived {}", m_audioFilePosition, m_audioDataSize, m_f_allDataReceived);
    if (!m_decoder && InBuff.bufferFilled() > 127) {
        if (!initializeDecoder()) return;
    }

    if (!m_f_stream) {
        if (m_controlCounter != 100) {
            if (m_f_ogg) { m_controlCounter = 100; }
            if ((millis() - m_pwf.ctime) > m_pwf.timeout) {
                AUDIO_LOG_ERROR("audioHeader reading timeout");
                stopSong();
                return;
            }
            bool m4aContainer = m_controlCounter == M4A_MOOV || m_controlCounter == M4A_UDTA || m_controlCounter == M4A_META || m_controlCounter == M4A_TRAK || m_controlCounter == M4A_MDIA ||
                                m_controlCounter == M4A_MINF || m_controlCounter == M4A_STBL;
            bool rangeComplete = m_rangeEndPos && m_audioFilePosition >= m_rangeEndPos && (InBuff.bufferFilled() > 0 || (m_codec == CODEC_M4A && m4aContainer));
            if (InBuff.bufferFilled() > m_pwf.maxFrameSize || (InBuff.bufferFilled() == m_audioFileSize) || m_f_allDataReceived || rangeComplete) {
                InBuff.bytesWasRead(readAudioHeader(InBuff.readSpace()));
            }
            if (m_controlCounter == 100) {
                if (m_audioDataStart > 0) { m_pwf.audioHeaderFound = true; }
                if (!m_audioDataSize) m_audioDataSize = m_audioFileSize;
            }
            return;
        } else {
            if (m_resumeFilePos == -1) {
                if (InBuff.bufferFilled() > 2 * InBuff.getMaxBlockSize() || (m_audioFileSize > 0 && m_audioFilePosition >= m_audioFileSize)) {
                    m_f_stream = true;
                    info(*this, Audio::evt_info, "stream ready");
                }
            }
        }
    }

    // if the buffer is often almost empty issue a warning - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_stream) {
        if (m_audioDataSize && m_audioFilePosition >= m_audioDataSize) {
            if (!m_f_allDataReceived) m_f_allDataReceived = true;
        }
        if (!m_audioDataSize && m_audioFilePosition == m_audioFileSize) {
            if (!m_f_allDataReceived) m_f_allDataReceived = true;
        }
        if (!m_f_allDataReceived) { streamDetection(m_pwf.availableBytes); }
    }

    if (m_fileStartTime > 0 && m_nominal_bitrate) {
        if (getBitRate() > 0)
            setAudioPlayTime(m_fileStartTime);
        else
            info(*this, Audio::evt_info, "can't set audio play time directly");
        m_fileStartTime = -1;
    }

    // end of file reached? - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_eof) { // m_f_eof and m_f_ID3v1TagFound will be set in playAudioData()
        if (m_f_ID3v1TagFound) {
            m_f_ID3v1TagFound = false;
            readID3V1Tag();
        }
        if (SamplesBuff.bufferFilled()) { // something to play before stopSong()
            playChunk();
            return;
        }
        stopSong();
        info(*this, Audio::evt_eof, "{}", m_lastHost.c_get());
        return;
    }
}
// ——————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::processWebStreamTS() {

    // first call, set some values to default ———————————————————————————————————
    if (m_f_firstCall) { // runs only one time per connection, prepare for start
        m_f_firstCall = false;
        m_f_m3u8data = true;
        m_audioFilePosition = 0;
        m_pwsst.f_firstPacket = true;
        m_pwsst.f_chunkFinished = false;
        m_pwsst.f_nextRound = false;
        m_pwsst.byteCounter = 0;
        m_t0 = millis();
        if (!m_pwsst.ts_packet.valid()) m_pwsst.ts_packet.alloc_array(m_pwsst.ts_packetsize, "m_pwsst.ts_packet"); // first init
        if (!m_decoder) {                                                                                          // first init
            getChunkSize(0, true);
            m_pwsst.chunkSize = 0;
            ts_parsePacket(0, 0, 0);
            m_pwsst.ts_packetPtr = 0;
            if (!initializeDecoder()) return;
        }
    } // —————————————————————————————————————————————————————————————————————————

    m_pwsst.ts_packetStart = 0;
    m_pwsst.ts_packetLength = 0;
nextRound:
    m_pwsst.f_nextRound = false;                     // set again by a packet read in this round; left over from an earlier round it made this function spin while the server sent nothing
    uint32_t availableBytes = m_client->available(); // available bytes in stream

    if (availableBytes) {
        /* If the m3u8 stream uses 'chunked data transfer' no content length is supplied. Then the chunk size determines the audio data to be processed.
           However, the chunk size in some streams is limited to 32768 bytes, although the chunk can be larger. Then the chunk size is
           calculated again. The data used to calculate (here readedBytes) the chunk size is not part of it.
        */
        uint16_t readedBytes = 0;
        uint32_t minAvBytes = 0;
        if (m_pwsst.f_chunkFinished) goto chunkFinished;
        if (m_f_chunked && m_pwsst.chunkSize == m_pwsst.byteCounter) {
            int chunkLen = getChunkSize(&readedBytes);
            if (chunkLen == -1) { // need more data
                vTaskDelay(10 / portTICK_PERIOD_MS);
                return;
            }
            if (chunkLen == -100) { // error
                stopSong();
                return;
            }
            m_pwsst.chunkSize += chunkLen;
            AUDIO_LOG_DEBUG("chunkLen {}, rb {}", chunkLen, readedBytes);
            if (chunkLen == 0) {
                m_pwsst.f_chunkFinished = true;
                m_pwsst.chunkSize = 0;
                m_pwsst.byteCounter = 0;
                goto chunkFinished;
            }
        }
        if (m_pwsst.chunkSize)
            minAvBytes = min3(availableBytes, m_pwsst.ts_packetsize - m_pwsst.ts_packetPtr, m_pwsst.chunkSize - m_pwsst.byteCounter);
        else
            minAvBytes = std::min(availableBytes, (uint32_t)(m_pwsst.ts_packetsize - m_pwsst.ts_packetPtr));

        int res = audioFileRead(m_pwsst.ts_packet.get() + m_pwsst.ts_packetPtr, minAvBytes);
        if (res > 0) {
            m_pwsst.ts_packetPtr += res;
            m_pwsst.byteCounter += res;
            if (m_pwsst.ts_packetPtr < m_pwsst.ts_packetsize) return; // not enough data yet, the process must be repeated if the packet size (188 bytes) is not reached
            m_pwsst.ts_packetPtr = 0;
            if (m_pwsst.f_firstPacket) { // search for ID3 Header in the first packet
                m_pwsst.f_firstPacket = false;
                uint8_t ID3_HeaderSize = process_m3u8_ID3_Header(m_pwsst.ts_packet.get());
                if (ID3_HeaderSize > m_pwsst.ts_packetsize) {
                    AUDIO_LOG_ERROR("ID3 Header is too big");
                    stopSong();
                    return;
                }
                if (ID3_HeaderSize) {
                    memcpy(m_pwsst.ts_packet.get(), &m_pwsst.ts_packet.get()[ID3_HeaderSize], m_pwsst.ts_packetsize - ID3_HeaderSize);
                    m_pwsst.ts_packetPtr = m_pwsst.ts_packetsize - ID3_HeaderSize;
                    return;
                }
            }
            if (!ts_parsePacket(&m_pwsst.ts_packet.get()[0], &m_pwsst.ts_packetStart, &m_pwsst.ts_packetLength)) {
                stopSong();
                AUDIO_LOG_ERROR("song stopped");
                return;
            }

            if (m_pwsst.ts_packetStart == 0 && m_pwsst.ts_packetLength == 188) { // dummy packet, ttps://livepeercdn.studio/hls/85c28sa2o8wppm58/index.m3u8?video=false
                AUDIO_LOG_DEBUG("dummy");
                m_pwsst.f_nextRound = true;
            } else if (m_pwsst.ts_packetLength) {
                size_t ws = InBuff.writeSpace();
                if (ws >= m_pwsst.ts_packetLength) {
                    memcpy(InBuff.getWritePtr(), m_pwsst.ts_packet.get() + m_pwsst.ts_packetStart, m_pwsst.ts_packetLength);
                    InBuff.bytesWritten(m_pwsst.ts_packetLength);
                    m_pwsst.f_nextRound = true;
                } else {
                    int t = 0;
                    memcpy(InBuff.getWritePtr(), m_pwsst.ts_packet.get() + m_pwsst.ts_packetStart, ws); // write everything that fits into the buffer
                    InBuff.bytesWritten(ws);
                    while (true) {
                        if (InBuff.writeSpace() >= m_pwsst.ts_packetLength - ws) {
                            memcpy(InBuff.getWritePtr(), &m_pwsst.ts_packet.get()[ws + m_pwsst.ts_packetStart], m_pwsst.ts_packetLength - ws); // write the rest
                            InBuff.bytesWritten(m_pwsst.ts_packetLength - ws);
                            break;
                        }
                        t++;
                        vTaskDelay(10 / portTICK_PERIOD_MS); // wait until the buffer is free
                        if (t == 10) {
                            AUDIO_LOG_ERROR("InBuff is full");
                            break;
                        }
                    }
                }
            }
            if (m_audioFileSize && m_pwsst.byteCounter > m_audioFileSize) {
                AUDIO_LOG_ERROR("byteCounter overflow, byteCounter: {}, contentlength: {}", m_pwsst.byteCounter, m_audioFileSize);
                return;
            }
            if (m_pwsst.chunkSize && m_pwsst.byteCounter > m_pwsst.chunkSize) {
                AUDIO_LOG_ERROR("byteCounter overflow, byteCounter: {}, chunkSize: {}", m_pwsst.byteCounter, m_pwsst.chunkSize);
                return;
            }
        }
    }
    if (m_audioFileSize && m_pwsst.byteCounter == m_audioFileSize) {
        if (InBuff.bufferFilled() < settings.BUFFER_TRESHOLD_HLS * 2) {
            m_f_continue = true;
            m_pwsst.byteCounter = 0;
            m_pwsst.ts_packetPtr = 0;
        }
        m_pwsst.f_nextRound = false;
        goto exit;
    }

chunkFinished:
    if (m_pwsst.f_chunkFinished) {
        if (InBuff.bufferFilled() < settings.BUFFER_TRESHOLD_HLS * 2) {
            m_pwsst.f_chunkFinished = false;
            m_f_continue = true;
            m_pwsst.byteCounter = 0;
            m_pwsst.chunkSize = 0;
            m_pwsst.ts_packetPtr = 0;
        }
        goto exit;
    }

    // if the buffer is often almost empty issue a warning - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_stream) { streamDetection(availableBytes); }

    // buffer fill routine  - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    {
        if (InBuff.bufferFilled() > settings.BUFFER_TRESHOLD_HLS && !m_f_stream) { // waiting for buffer filled
            m_f_stream = true;                                                     // ready to play the audio data
            uint16_t filltime = millis() - m_t0;
            info(*this, Audio::evt_info, "stream ready");
            info(*this, Audio::evt_info, "buffer filled in {} ms", filltime);
        }
    }
    if (m_pwsst.f_nextRound) { goto nextRound; }
exit:
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::processWebStreamHLS() {

    // first call, set some values to default - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (m_f_firstCall) { // runs only ont time per connection, prepare for start
        m_f_firstCall = false;
        m_f_m3u8data = true;
        m_t0 = millis();
        m_controlCounter = 0;
        m_audioFilePosition = 0;
        m_pwsHLS.ID3BuffSize = 4096;
        m_pwsHLS.availableBytes = 0;
        m_pwsHLS.firstBytes = true;
        m_pwsHLS.f_chunkFinished = false;
        m_pwsHLS.byteCounter = 0;
        m_pwsHLS.chunkSize = 0;
        m_pwsHLS.ID3WritePtr = 0;
        m_pwsHLS.ID3ReadPtr = 0;
        m_pwsHLS.ID3Buff.alloc(m_pwsHLS.ID3BuffSize, "m_pwsHLS.ID3Buff");
        getChunkSize(0, true);
        if (!m_decoder && !initializeDecoder()) return;
        m_pwsHLS.maxFrameSize = InBuff.getMaxBlockSize(); // every mp3/aac frame is not bigger
    }

    if (m_dataMode != AUDIO_DATA) return; // guard

    m_pwsHLS.availableBytes = m_client->available();
    if (m_pwsHLS.availableBytes) { // an ID3 header could come here
        uint16_t readedBytes = 0;

        if (m_f_chunked && !m_pwsHLS.chunkSize) {
            m_pwsHLS.chunkSize = getChunkSize(&readedBytes);
            if (m_pwsHLS.chunkSize == -1) { // need more data
                vTaskDelay(10 / portTICK_PERIOD_MS);
                return;
            }
            if (m_pwsHLS.chunkSize == -100) { // error
                stopSong();
                return;
            }
            m_pwsHLS.byteCounter += readedBytes;
        }

        if (m_pwsHLS.firstBytes) {
            if (m_pwsHLS.ID3WritePtr < m_pwsHLS.ID3BuffSize) {
                m_pwsHLS.ID3WritePtr += audioFileRead(&m_pwsHLS.ID3Buff[m_pwsHLS.ID3WritePtr], m_pwsHLS.ID3BuffSize - m_pwsHLS.ID3WritePtr);
                return;
            }
            if (m_controlCounter < 100) {
                int res = read_ID3_Header(&m_pwsHLS.ID3Buff[m_pwsHLS.ID3ReadPtr], m_pwsHLS.ID3BuffSize - m_pwsHLS.ID3ReadPtr);
                if (res >= 0) m_pwsHLS.ID3ReadPtr += res;
                if (m_pwsHLS.ID3ReadPtr > m_pwsHLS.ID3BuffSize) {
                    AUDIO_LOG_ERROR("buffer overflow");
                    stopSong();
                    return;
                }
                return;
            }
            if (m_controlCounter != 100) return;

            size_t ws = InBuff.writeSpace();
            if (ws >= m_pwsHLS.ID3BuffSize - m_pwsHLS.ID3ReadPtr) {
                memcpy(InBuff.getWritePtr(), &m_pwsHLS.ID3Buff[m_pwsHLS.ID3ReadPtr], m_pwsHLS.ID3BuffSize - m_pwsHLS.ID3ReadPtr);
                InBuff.bytesWritten(m_pwsHLS.ID3BuffSize - m_pwsHLS.ID3ReadPtr);
            } else {
                int t = 0;
                memcpy(InBuff.getWritePtr(), &m_pwsHLS.ID3Buff[m_pwsHLS.ID3ReadPtr], ws);
                InBuff.bytesWritten(ws);
                while (true) {
                    if (InBuff.writeSpace() >= m_pwsHLS.ID3BuffSize - (m_pwsHLS.ID3ReadPtr + ws)) {
                        memcpy(InBuff.getWritePtr(), &m_pwsHLS.ID3Buff[ws + m_pwsHLS.ID3ReadPtr], m_pwsHLS.ID3BuffSize - (m_pwsHLS.ID3ReadPtr + ws)); // write everything that fits into the buffer
                        InBuff.bytesWritten(m_pwsHLS.ID3BuffSize - (m_pwsHLS.ID3ReadPtr + ws));
                        break;
                    }
                    t++;
                    vTaskDelay(10 / portTICK_PERIOD_MS); // wait until the buffer is free
                    if (t == 10) {
                        AUDIO_LOG_ERROR("InBuff is full");
                        break;
                    }
                }
            }
            m_pwsHLS.ID3Buff.reset();
            m_pwsHLS.byteCounter += m_pwsHLS.ID3BuffSize;
            m_pwsHLS.firstBytes = false;
        }

        size_t bytesWasWritten = 0;
        if (InBuff.writeSpace() >= m_pwsHLS.availableBytes) {
            //    if(availableBytes > 1024) availableBytes = 1024; // 1K throttle
            bytesWasWritten = audioFileRead(InBuff.getWritePtr(), m_pwsHLS.availableBytes);
        } else {
            bytesWasWritten = audioFileRead(InBuff.getWritePtr(), InBuff.writeSpace());
        }
        InBuff.bytesWritten(bytesWasWritten);

        m_pwsHLS.byteCounter += bytesWasWritten;

        if (m_pwsHLS.byteCounter == m_audioFileSize || m_pwsHLS.byteCounter == m_pwsHLS.chunkSize) {
            m_pwsHLS.f_chunkFinished = true;
            m_pwsHLS.byteCounter = 0;
        }
    }

    if (m_pwsHLS.f_chunkFinished) {
        if (InBuff.bufferFilled() < settings.BUFFER_TRESHOLD_HLS * 2) {
            m_pwsHLS.f_chunkFinished = false;
            m_f_continue = true;
        }
    }

    // if the buffer is often almost empty issue a warning or try a new connection - - - - - - - - - - - - - - - - - - -
    if (m_f_stream) { streamDetection(m_pwsHLS.availableBytes); }

    if (InBuff.bufferFilled() > settings.BUFFER_TRESHOLD_HLS && !m_f_stream) { // waiting for buffer filled
        m_f_stream = true;                                                     // ready to play the audio data
        // uint16_t filltime = millis() - m_t0;
        info(*this, Audio::evt_info, "stream ready");
        // info(*this, Audio::evt_info, "buffer filled in {} ms", filltime);
    }
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::playAudioData() {

    if (m_f_eof || m_f_lockInBuffer || !m_f_stream || m_f_stopRequested || m_f_restartRequested) {
        vTaskDelay(1 / portTICK_PERIOD_MS);
        return;
    } // guard, stream not ready or eof reached or InBuff is locked or not running or about to be stopped
    if (SamplesBuff.bufferFilled()) { playChunk(); } // guard, play samples first

    if (m_validSamples) {
        cacheSamples();
        return;
    }
    //--------------------------------------------------------------------------------
    m_pad.count = 0;
    m_pad.bytesToDecode = InBuff.readSpace();
    m_pad.bytesDecoded = 0;

    if (m_f_firstPlayCall) {
        m_f_firstPlayCall = false;
        m_audioDataReadPtr = 0;
        m_pad.count = 0;
        m_pad.oldAudioDataSize = 0;
        m_bytesNotConsumed = 0;
        m_pad.lastFrames = false;
    }
    //--------------------------------------------------------------------------------

    if (!isFile() && !isStream()) return;

    xSemaphoreTake(mutex_audioTaskIsDecoding, 1 * configTICK_RATE_HZ);
    {
        m_pad.bytesDecoded = 0;
        if (isFile()) {
            if (!m_audioDataSize) goto exit; // no data to decode if filesize is 0
            if (m_audioDataSize - m_audioDataReadPtr == 128) {
                m_f_ID3v1TagFound = true;
                m_f_eof = true;
                goto exit;
            }
            if (m_audioDataSize <= m_audioDataReadPtr) {
                m_f_eof = true;
                goto exit;
            }

            if (m_audioDataStart + m_audioDataSize <= m_audioFilePosition) m_f_allDataReceived = true;
            if (m_audioDataSize - m_audioDataReadPtr <= InBuff.getMaxBlockSize()) m_pad.lastFrames = true;

            if (m_pad.lastFrames) {
                m_pad.bytesToDecode = std::min(InBuff.readSpace(), (size_t)(m_audioDataSize - m_audioDataReadPtr));
                m_pad.bytesDecoded = sendBytes(InBuff.getReadPtr(), m_pad.bytesToDecode);
            } else {
                m_pad.bytesToDecode = InBuff.readSpace();
                if (m_pad.bytesToDecode >= InBuff.getMaxBlockSize()) { m_pad.bytesDecoded = sendBytes(InBuff.getReadPtr(), m_pad.bytesToDecode); }
            }
        }

        if ((isStream())) {
            if (m_f_allDataReceived) { // Google TTS, OpenAI
                m_pad.lastFrames = true;
                if (!InBuff.bufferFilled()) {
                    m_f_eof = true;
                    goto exit;
                }
            }
            if (m_pad.lastFrames) {
                if (m_f_chunked) {
                    m_pad.bytesToDecode = InBuff.readSpace();
                } else {
                    m_pad.bytesToDecode = std::min(InBuff.readSpace(), (size_t)(m_audioDataStart + m_audioDataSize - m_audioDataReadPtr));
                }
                m_pad.bytesDecoded = sendBytes(InBuff.getReadPtr(), m_pad.bytesToDecode);
            } else {
                m_pad.bytesToDecode = InBuff.readSpace();
                // Ogg: a whole page is enough; maxBlockSize is the largest possible page and would hold back 64 KB all the time
                bool ready = m_pad.bytesToDecode >= InBuff.getMaxBlockSize() || (m_f_ogg && oggPageComplete(InBuff.getReadPtr(), m_pad.bytesToDecode));
                if (ready) { m_pad.bytesDecoded = sendBytes(InBuff.getReadPtr(), m_pad.bytesToDecode); }
            }
        }

        if (m_pad.bytesDecoded > 0) {
            InBuff.bytesWasRead(m_pad.bytesDecoded);
            if (m_decoder->isAudioDecoding()) m_audioDataReadPtr += m_pad.bytesDecoded; // Just count the audio data
        }
    }
exit:
    xSemaphoreGive(mutex_audioTaskIsDecoding);
    AUDIO_LOG_DEBUG("m_audioDataReadPtr {}, m_audioDataSize {}", m_audioDataReadPtr, m_audioDataSize);
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
std::vector<ps_ptr<char>> Audio::readHeader() {

    uint16_t                  pos = 0;
    std::vector<ps_ptr<char>> hdr_lines;
    m_httpRespHdrBuff.clear();

    const uint32_t start = millis();
    uint32_t       tail = 0;     // the last four bytes read, to find the end of the header also when the buffer is full
    size_t         overflow = 0; // bytes read after the buffer was full

    while (true) { // read the header first and store it in m_httpRespHdrBuff
        int c = audioFileRead();
        if (c < 0) {
            if (!m_client->connected()) { // closed by the server (or reset) and nothing left to read: no use waiting
                AUDIO_LOG_WARN("connection closed before the response header");
                hdr_lines.clear();
                return hdr_lines;
            }
            if (millis() - start > 5000) { // for the whole header, not for each byte
                AUDIO_LOG_ERROR("timeout");
                hdr_lines.clear();
                return hdr_lines;
            }
            vTaskDelay(10 / portTICK_PERIOD_MS);
            continue;
        }
        tail = (tail << 8) | (uint8_t)c;

        if (pos < m_httpRespHdrBuff.size() - 1) {
            m_httpRespHdrBuff[pos++] = c;
        } else if (pos == m_httpRespHdrBuff.size() - 1) { // header longer than the buffer: read on to its end, so that the stream data starts in the right place
            AUDIO_LOG_WARN("responseHeaderline overflow");
            pos++;
        } else if (++overflow > 4 * m_httpRespHdrBuff.size()) { // this is not a header, and reading on would never give the other tasks a turn
            AUDIO_LOG_ERROR("no end of the response header");
            m_client->stop();
            hdr_lines.clear();
            return hdr_lines;
        }
        if (tail == 0x0D0A0D0A || (tail & 0xFFFF) == 0x0A0A) break;
    }

    pos = 0;

    while (true) { // m_httpRespHdrBuff -> vec hdr_lines
        int idx = m_httpRespHdrBuff.index_of('\n', pos);
        if (idx < 0) break;
        ps_ptr<char> line = m_httpRespHdrBuff.substr(pos, idx - pos);
        line.remove_chars("\r");
        if (line.valid()) hdr_lines.push_back(std::move(line));
        pos = idx + 1;
    }
    return hdr_lines;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
Audio::HeaderResult Audio::parseHeaderLine(ps_ptr<char> name, ps_ptr<char> value, ps_ptr<char>& redirectUrl) {

    if (name.starts_with_icase("icy-")) {
        // —— ICY BLOCK ————————————————————————————————————————————————————————————————————————————————————————————
        m_phreh.f_icy_data = true;
        latinToUTF8(value);
        if (name.equals_icase("icy-genre")) { info(*this, Audio::evt_genre, "{}", value); }  // Ambient, Rock, etc
        if (name.equals_icase("icy-logo")) { info(*this, Audio::evt_icylogo, "{}", value); } // https://www.0nradio.com/logos/0n-70s_600x600.jpg
        if (name.equals_icase("icy-name")) { info(*this, Audio::evt_name, "{}", value); }
        if (name.equals_icase("icy-url")) { info(*this, Audio::evt_icyurl, "{}", value); }
        if (name.equals_icase("icy-description")) { info(*this, Audio::evt_icydescription, "{}", value); }
        if (name.equals_icase("icy-metaint")) { m_metaint = value.to_uint32(); }
        //    if (name.equals_icase("icy-br")) { m_nominal_bitrate = value.to_uint32() * 1000; }
        return HeaderResult::Continue;
    } // —— END ICY BLOCK ————————————————————————————————————————————————————————————————————————————————————————

    if (name.equals_icase("content-type")) { // content-type: text/html; charset=UTF-8
        int idx = value.index_of(';');
        if (idx > 0) value[idx] = '\0';
        if (parseContentType(value)) { return HeaderResult::ContentTypeSeen; }
    }

    else if (name.equals_icase("content-encoding")) {
        info(*this, Audio::evt_info, "{}:{}", name, value);
        if (value.contains("gzip")) { // sent although the request says identity; a playlist is inflated, audio is refused (lastToDo)
            m_f_contentGzip = true;
        }
    }

    else if (name.equals_icase("content-disposition")) { // e.g we have this headerline:  content-disposition: attachment; filename=stream.asx
        int idx = value.index_of_icase("filename=");
        if (idx >= 0) {
            ps_ptr<char> fn;
            fn.assign(value.get() + idx + 9); // Position directly after "filename="
            fn.replace("\"", "");             // remove '\"' around filename if present
            info(*this, Audio::evt_info, "Filename is {}", fn.get());
        }
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("connection")) {
        if (value.contains_with_icase("close")) {
            m_f_connectionClose = true;
            info(*this, Audio::evt_info, "server connection mode: close");
        } else {
            m_f_connectionClose = false;
            info(*this, Audio::evt_info, "server connection mode: {}", value.c_get());
        }
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("content-length")) {
        m_audioFileSize = value.to_uint32();
        info(*this, Audio::evt_info, "content-length: {}", m_audioFileSize);
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("transfer-encoding")) {
        if (value.ends_with_icase("chunked")) { // Station provides chunked transfer
            m_f_chunked = true;
            info(*this, Audio::evt_info, "chunked data transfer");
            m_chunkcount = 0; // Expect chunkcount in DATA
            return HeaderResult::Continue;
        }
        AUDIO_LOG_WARN("{}: {}", name, value); // gzip, deflae,br ?
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("accept-ranges")) {
        if (value.ends_with_icase("bytes")) m_f_acceptRanges = true;
        // AUDIO_LOG_INFO("{}:{}", name, value);
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("content-range")) {
        info(*this, Audio::evt_info, "{}: {}", name, value);
        m_f_acceptRanges = true;
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("www-authenticate")) {
        AUDIO_LOG_WARN("authentification failed, wrong credentials?");
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("server")) {
        info(*this, Audio::evt_info, "{}: {}", name, value);
        return HeaderResult::Continue;
    }

    else if (name.starts_with_icase("http/")) { // HTTP status error code
        int sc = atoi(name.get() + 9);
        if (sc > 310) { // e.g. HTTP/1.1 301 Moved Permanently, HTTP/1.1 302 Found
            info(*this, Audio::evt_streamtitle, "{}", name.get());
            return HeaderResult::Error;
        }
        return HeaderResult::Continue;
    }

    else if (name.equals_icase("location")) {
        redirectUrl = value;
        return HeaderResult::Redirect;
    }

    else {
        ;
    }

    return HeaderResult::Continue;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::parseHttpResponseHeader() { // this is the response to a GET / request

    if (m_dataMode != HTTP_RESPONSE_HEADER) return false;
    m_metaint = 0; // no metaint yet
    m_f_contentGzip = false; // set again by a Content-Encoding header

    m_phreh.reset();
    bool         ct_seen = false;
    int          pos = 0;
    ps_ptr<char> name;
    ps_ptr<char> value;
    ps_ptr<char> redirectUrl;

    auto header = readHeader();
    if (header.empty()) {
        if (m_playlistFormat == FORMAT_M3U8 && hlsFailover("no response")) { // the request goes again over the other connection
            httpPrint(m_currentHost.get());
            return true; // m_dataMode is HTTP_RESPONSE_HEADER again, the next loop reads the new response
        }
        goto exit;
    }

    for (auto& rhl : header) { // read the header line for line
        // rhl.println();
        int colon = rhl.index_of(':');
        if (colon < 0) {
            name = rhl;
            value.reset();
        } else {
            name = rhl.substr(0, colon);
            value = rhl.substr(colon + 1);
            value.trim();
        }
        switch (parseHeaderLine(name, value, redirectUrl)) {
            case HeaderResult::Continue: break;
            case HeaderResult::ContentTypeSeen: ct_seen = true; break;
            case HeaderResult::Redirect:
                if (redirectUrl.starts_with("/") && m_currentHost.valid()) { // Location without a server name: same server, e.g. /live/stream.mp3
                    auto         cur = dismantle_host(m_currentHost.get());
                    ps_ptr<char> absUrl;
                    if (redirectUrl.starts_with("//")) {
                        absUrl.assignf("{}:{}", cur.ssl ? "https" : "http", redirectUrl);
                    } else {
                        absUrl.assignf("{}://{}{}", cur.ssl ? "https" : "http", cur.rqh_host, redirectUrl);
                    }
                    redirectUrl.clone_from(absUrl);
                }
                if (redirectUrl.starts_with("http")) {
                    m_client->stop();
                    httpPrint(redirectUrl.c_get());
                    return true;
                }
                // http://live.rockmelodic-radio.com:8124/ --> Location:index.html?sid=1
                // so do nothing and try a different user agent
                break;
            case HeaderResult::Error: goto exit;
        }
        AUDIO_LOG_DEBUG("name: {}, value; {}", name, value);
    }

    if (ct_seen) {
        goto lastToDo;
    } else {
        goto exit;
    }

exit: // termination condition
    m_dataMode = AUDIO_NONE;
    stopSong();
    return false;

lastToDo:
    m_f_failoverTried = false;
    (m_f_lastRequestPl ? m_plFailovers : m_segFailovers) = 0; // a request on this connection succeeded
    m_streamType = ST_WEBSTREAM;
    if (m_audioFileSize > 0) m_streamType = ST_WEBFILE; // content length found
    if (m_phreh.f_icy_data) m_streamType = ST_WEBSTREAM;
    if (m_f_tts) m_streamType = ST_WEBSTREAM; // this is from AI or GoogleTTS(AI response)

    if (ct_seen && m_playlistFormat == FORMAT_M3U8 && !m_m3u8_host.valid()) { m_m3u8_host = m_currentHost; }

    if (m_f_contentGzip && m_playlistFormat == FORMAT_NONE) { // only playlists are inflated
        AUDIO_LOG_ERROR("can't extract gzip");
        goto exit;
    }

    if (m_codec != CODEC_NONE) {
        m_dataMode = AUDIO_DATA; // Expecting data now
    } else if (m_playlistFormat != FORMAT_NONE) {
        m_dataMode = AUDIO_PLAYLISTINIT; // playlist expected
        // AUDIO_LOG_INFO("now parse playlist");
    } else {
        if (m_content_type == "text/html") { // SHOUTcast http://server1.chilltrax.com:9000/
            if (!m_f_alternative_user_agent && m_policy.userAgentRetry.valid()) {
                m_f_alternative_user_agent = true;
                m_client->stop();
                AUDIO_LOG_INFO("The http-request was unsuccessful; use a different User-Agent");
                httpPrint(m_currentHost.c_get());
                return true;
            }
            AUDIO_LOG_INFO("{} is probably an HTML page", m_currentHost.c_get());
        } else {
            AUDIO_LOG_INFO("unknown content found at: {}, content type is: {}", m_currentHost.c_get(), m_content_type);
        }
        goto exit;
    }

    AUDIO_LOG_DEBUG("playlistFormat {}, dataMode {}, streamType: {}", plsFmtStr[m_playlistFormat], dataModeStr[m_dataMode], streamTypeStr[m_streamType]);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::parseHttpRangeHeader() { // this is the response to a Range request

    if (m_dataMode != HTTP_RANGE_HEADER) return false;

    ps_ptr<char> name;
    ps_ptr<char> value;
    ps_ptr<char> redirectUrl;

    auto header = readHeader();
    if (header.empty()) goto exit;

    for (auto& rhl : header) { // read the header line for line
        // rhl.println();
        int colon = rhl.index_of(':');
        if (colon < 0) {
            name = rhl;
            value.reset();
        } else {
            name = rhl.substr(0, colon);
            value = rhl.substr(colon + 1);
            value.trim();
        }
        switch (parseHeaderLine(name, value, redirectUrl)) {
            case HeaderResult::Continue: break;
            case HeaderResult::Error: goto exit;
            default: break;
        }
    }
    goto lastToDo;

exit:
    return false;
lastToDo:
    m_dataMode = AUDIO_DATA;
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::initializeDecoder() {
    if (m_decoder) {
        AUDIO_LOG_WARN("stopSong first");
        return true;
    }
    m_codec = determineCodec(m_codec); // OGG cn be VORBIS, FLAC or OPUS, contentType must not always be correct

    const char* type = nullptr;
    switch (m_codec) {
        case CODEC_MP3:
            type = "MP3";
            InBuff.setMaxBlocksize(m_frameSizeMP3);
            break;
        case CODEC_AAC:
            type = "AAC";
            InBuff.setMaxBlocksize(m_frameSizeAAC);
            break;
        case CODEC_M4A:
            type = "AAC";
            InBuff.setMaxBlocksize(m_frameSizeAAC);
            break;
        case CODEC_FLAC:
            type = "FLAC";
            InBuff.setMaxBlocksize(m_frameSizeFLAC);
            break;
        case CODEC_OPUS:
            type = "OPUS";
            InBuff.setMaxBlocksize(m_frameSizeOPUS);
            break;
        case CODEC_VORBIS:
            type = "VORBIS";
            InBuff.setMaxBlocksize(m_frameSizeVORBIS);
            break;
        case CODEC_WAV:
            type = "WAV";
            InBuff.setMaxBlocksize(m_frameSizeWav);
            break;
        default:
            AUDIO_LOG_ERROR("unknown decoder");
            stopSong();
            return false;
            break;
    }

    if (type) {
        m_decoder = createDecoder(type);
        if (!m_decoder || !m_decoder->init(m_outbuffSize)) {
            AUDIO_LOG_ERROR("The {} decoder could not be initialized", type);
            stopSong();
            return false;
        }
    }
    info(*this, Audio::evt_info, "{}Decoder has been initialized", m_decoder->whoIsIt());
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::parseContentType(ps_ptr<char> ct) {
    m_content_type = ct;
    enum : int { CT_NONE, CT_MP3, CT_AAC, CT_M4A, CT_WAV, CT_FLAC, CT_PLS, CT_M3U, CT_ASX, CT_M3U8, CT_TXT, CT_AACP, CT_OPUS, CT_OGG, CT_VORBIS };

    // MIME types and their CT_Val values
    static const struct {
        const char* mime_type;
        int         ct_val;
    } mime_map[] = {
        {"audio/mpeg", CT_MP3},
        {"audio/mpeg3", CT_MP3},
        {"audio/x-mpeg", CT_MP3},
        {"audio/x-mpeg-3", CT_MP3},
        {"audio/mp3", CT_MP3},
        {"audio/aac", CT_AAC},
        {"audio/x-aac", CT_AAC},
        {"audio/aacp", CT_AAC},
        {"video/mp2t", CT_AAC},
        {"audio/mp2t", CT_AAC},
        {"video/m2ts", CT_AAC},
        {"audio/mp4", CT_M4A},
        {"audio/m4a", CT_M4A},
        {"audio/x-m4a", CT_M4A},
        {"audio/wav", CT_WAV},
        {"audio/x-wav", CT_WAV},
        {"audio/flac", CT_FLAC},
        {"audio/x-flac", CT_FLAC},
        {"audio/scpls", CT_PLS},
        {"audio/x-scpls", CT_PLS},
        {"application/pls+xml", CT_PLS},
        {"audio/mpegurl", CT_M3U},
        {"audio/x-mpegurl", CT_M3U},
        {"audio/ms-asf", CT_ASX},
        {"video/x-ms-asf", CT_ASX},
        {"audio/x-ms-asx", CT_ASX},
        {"application/ogg", CT_OGG},
        {"audio/ogg", CT_OGG},
        {"application/vnd.apple.mpegurl", CT_M3U8},
        {"application/hls+xml", CT_M3U8},
        {"application/x-mpegurl", CT_M3U8},
        {"application/octet-stream", CT_TXT},
        {"binary/octet-stream", CT_TXT},
        {"application/asx", CT_TXT},
        {"video/asf", CT_TXT},
        {"text/html", CT_TXT},
        {"text/plain", CT_TXT},
        {"application/json", CT_TXT},
        {NULL, CT_NONE} // Final marker
    };

    ct.trim();

    m_codec = CODEC_NONE;
    int ct_val = CT_NONE;

    // Search in the Lookup table
    for (int i = 0; mime_map[i].mime_type != NULL; i++) {
        ct.toLowerCase();
        if (ct.equals(mime_map[i].mime_type)) {
            ct_val = mime_map[i].ct_val;
            break;
        }
    }

    // Special cases for video/mp2t and audio/mp2t
    if (ct_val == CT_AAC && (ct == "video/mp2t" || ct == "audio/mp2t") && m_m3u8Codec == CODEC_MP3) { ct_val = CT_MP3; }
    // Special case for audio/mpegurl
    if (ct_val == CT_M3U && (ct == "audio/mpegurl" || ct == "audio/x-mpegurl") && m_expectedPlsFmt == FORMAT_M3U8) { ct_val = CT_M3U8; }
    // Special case for application/json
    if (ct_val == CT_TXT && ct == "application/json" && m_expectedPlsFmt == FORMAT_M3U8) { ct_val = CT_M3U8; }

    // exam for invalid content types
    if (ct_val == CT_NONE) {
        AUDIO_LOG_WARN("ContentType {} not supported", ct);
        return false;
    }

    // allocation of m_codec and m_playlist format
    switch (ct_val) {
        case CT_MP3: m_codec = CODEC_MP3; break;
        case CT_AAC: m_codec = CODEC_AAC; break;
        case CT_M4A: m_codec = CODEC_M4A; break;
        case CT_FLAC: m_codec = CODEC_FLAC; break;
        case CT_OPUS:
            m_codec = CODEC_OPUS;
            m_f_ogg = true;
            break;
        case CT_VORBIS:
            m_codec = CODEC_VORBIS;
            m_f_ogg = true;
            break;
        case CT_WAV: m_codec = CODEC_WAV; break;
        case CT_OGG:
            m_codec = CODEC_OGG;
            m_f_ogg = true;
            break;
        case CT_PLS: m_playlistFormat = FORMAT_PLS; break;
        case CT_M3U: m_playlistFormat = FORMAT_M3U; break;
        case CT_ASX: m_playlistFormat = FORMAT_ASX; break;
        case CT_M3U8: m_playlistFormat = FORMAT_M3U8; break;
        case CT_TXT:
            if (m_expectedCodec == CODEC_AAC) m_codec = CODEC_AAC;
            if (m_expectedCodec == CODEC_MP3) m_codec = CODEC_MP3;
            if (m_expectedCodec == CODEC_FLAC) m_codec = CODEC_FLAC;
            if (m_expectedPlsFmt == FORMAT_ASX) m_playlistFormat = FORMAT_ASX;
            if (m_expectedPlsFmt == FORMAT_M3U) m_playlistFormat = FORMAT_M3U;
            if (m_expectedPlsFmt == FORMAT_M3U8) m_playlistFormat = FORMAT_M3U8;
            if (m_expectedPlsFmt == FORMAT_PLS) m_playlistFormat = FORMAT_PLS;
            break;
        default: AUDIO_LOG_ERROR("{}, unsupported audio format", ct); return false;
    }

    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::showstreamtitle(char* st) {
    if (!st) return;
    // example for ml:
    // StreamTitle='Oliver Frank - Mega Hitmix';StreamUrl='www.radio-welle-woerthersee.at';
    // or adw_ad='true';durationMilliseconds='10135';adId='34254';insertionType='preroll';
    // html: 'Bielszy odcie&#324; bluesa 682 cz.1' --> 'Bielszy odcień bluesa 682 cz.1'

    ps_ptr<char> ml;
    ps_ptr<char> title;
    ps_ptr<char> artist;
    ps_ptr<char> streamTitle;
    ps_ptr<char> sUrl;
    ml.htmlToUTF8(st); // convert to UTF-8

    int16_t idx1 = 0, idx2, idx4, idx5, idx6, idx7, titleLen = 0, artistLen = 0, titleStart = 0, artistStart = 0;

    // if(idx1 < 0) idx1 = indexOf(ml, "Title:", 0); // Title found (e.g. https://stream-hls.bauermedia.pt/comercial.aac/playlist.m3u8)
    // if(idx1 < 0) idx1 = indexOf(ml, "title:", 0); // Title found (e.g. #EXTINF:10,title="The Dan Patrick Show (M-F 9a-12p ET)",artist="zc1401"

    if (ml.index_of("StreamTitle='<?xml version=", 0) == 0) {
        /* e.g. xmlStreamTitle
              StreamTitle='<?xml version="1.0" encoding="utf-8"?><RadioInfo><Table><DB_ALBUM_ID>37364</DB_ALBUM_ID>
              <DB_ALBUM_IMAGE>00000037364.jpg</DB_ALBUM_IMAGE><DB_ALBUM_NAME>Boyfriend</DB_ALBUM_NAME>
              <DB_ALBUM_TYPE>Single</DB_ALBUM_TYPE><DB_DALET_ARTIST_NAME>DOVE CAMERON</DB_DALET_ARTIST_NAME>
              <DB_DALET_ITEM_CODE>CD4161</DB_DALET_ITEM_CODE><DB_DALET_TITLE_NAME>BOYFRIEND</DB_DALET_TITLE_NAME>
              <DB_FK_SITE_ID>2</DB_FK_SITE_ID><DB_IS_MUSIC>1</DB_IS_MUSIC><DB_LEAD_ARTIST_ID>26303</DB_LEAD_ARTIST_ID>
              <DB_LEAD_ARTIST_NAME>Dove Cameron</DB_LEAD_ARTIST_NAME><DB_RADIO_IMAGE>cidadefm.jpg</DB_RADIO_IMAGE>
              <DB_RADIO_NAME>Cidade</DB_RADIO_NAME><DB_SONG_ID>120126</DB_SONG_ID><DB_SONG_LYRIC>60981</DB_SONG_LYRIC>
              <DB_SONG_NAME>Boyfriend</DB_SONG_NAME></Table><AnimadorInfo><TITLE>Cidade</TITLE>
              <START_TIME_UTC>2022-11-15T22:00:00+00:00</START_TIME_UTC><END_TIME_UTC>2022-11-16T06:59:59+00:00
              </END_TIME_UTC><SHOW_NAME>Cidade</SHOW_NAME><SHOW_HOURS>22h às 07h</SHOW_HOURS><SHOW_PANEL>0</SHOW_PANEL>
              </AnimadorInfo></RadioInfo>';StreamUrl='';
        */
        idx4 = ml.index_of("<DB_DALET_TITLE_NAME>");
        idx5 = ml.index_of("</DB_DALET_TITLE_NAME>");
        idx6 = ml.index_of("<DB_LEAD_ARTIST_NAME>");
        idx7 = ml.index_of("</DB_LEAD_ARTIST_NAME>");
        if (idx4 == -1 || idx5 == -1) return;
        titleStart = idx4 + 21; // <DB_DALET_TITLE_NAME>
        titleLen = idx5 - titleStart;

        if (idx6 != -1 && idx7 != -1) {
            artistStart = idx6 + 21; // <DB_LEAD_ARTIST_NAME>
            artistLen = idx7 - artistStart;
        }
        if (titleLen) title.assign(ml.get() + titleStart, titleLen);
        if (artistLen) artist.assign(ml.get() + artistStart, artistLen);

        if (title.valid() && artist.valid()) {
            streamTitle.assign(title.get());
            streamTitle.append(" - ");
            streamTitle.append(artist.get());
        } else if (title.valid()) {
            streamTitle.assign(title.get());
        } else if (artist.valid()) {
            streamTitle.assign(artist.get());
        }
    }

    else if (ml.starts_with("StreamTitle='';")) {
        streamTitle = "";
    }

    else if (ml.index_of("StreamTitle='") == 0) {
        int start = 13;
        int end = ml.index_of("';", start);
        if (end < 0) end = ml.index_of("'", start); // fallback — when the station is transmitting incorrectly
        if (end > start) {
            int len = end - start;
            streamTitle.assign(ml.get() + start, len);
        }
    }

    else if (ml.starts_with("Grouping:")) {
        streamTitle.assign(ml.get() + 9);
    }

    else if (ml.starts_with("#EXTINF")) {
        // extraxt StreamTitle from m3u #EXTINF line to icy-format
        // orig: #EXTINF:10,title="text="TitleName",artist="ArtistName"
        // conv: StreamTitle=TitleName - ArtistName
        // orig: #EXTINF:10,title="text=\"Spot Block End\" amgTrackId=\"9876543\"",artist=" ",url="length=\"00:00:00\""
        // conv: StreamTitle=text=\"Spot Block End\" amgTrackId=\"9876543\" -

        idx1 = ml.index_of("title=\"");
        idx2 = ml.index_of("artist=\"");
        if (idx1 > 0) {
            int titleStart = idx1 + 7;
            int idx3 = ml.index_of("\"", titleStart);
            if (idx3 > titleStart) {
                int titleLength = idx3 - titleStart;
                title.assign(ml.get() + titleStart, titleLength);
                if (title.starts_with("text=\\")) { // #EXTINF:10,title="text=\"Spot Block End\"",artist=" ",
                    titleStart += 7;
                    idx3 = ml.index_of("\\", titleStart);
                    if (idx3 > titleStart) {
                        int titleLength = idx3 - titleStart;
                        title.assign(ml.get() + titleStart, titleLength);
                    }
                }
            }
        }
        if (idx2 > 0) {
            int artistStart = idx2 + 8;
            int idx3 = ml.index_of("\"", artistStart);
            if (idx3 > artistStart) {
                int artistLength = idx3 - artistStart;
                artist.assign(ml.get() + artistStart, artistLength);
                if (strcmp(artist.get(), " ") == 0) artist.reset();
            }
        }
        if (title.valid() && artist.valid()) {
            streamTitle.assign(title.get());
            streamTitle.append(" - ");
            streamTitle.append(artist.get());
        } else if (title.valid()) {
            streamTitle.assign(title.get());
        } else if (artist.valid()) {
            streamTitle.assign(artist.get());
        }
    } else {
        ;
    }

    if (ml.index_of("StreamUrl=", 0) > 0) {
        idx1 = ml.index_of("StreamUrl=", 0);
        idx2 = ml.index_of(";", idx1);
        if (idx1 >= 0 && idx2 > idx1) { // StreamURL found
            uint16_t len = idx2 - idx1;
            sUrl.assign(ml.get() + idx1, len);
            if (!sUrl.equals(m_streamURL.c_get())) {
                info(*this, Audio::evt_info, "Stream URL: {}", sUrl.c_get()); // e.g. StreamUrl='http://myUrl.com'
                m_streamURL = sUrl;
            }
        }
    }

    if (ml.index_of("adw_ad=", 0) > 0) {
        idx1 = ml.index_of("adw_ad=", 0);
        if (idx1 >= 0) { // Advertisement found
            idx1 = ml.index_of("durationMilliseconds=", 0);
            idx2 = ml.index_of(";", idx1);
            if (idx1 >= 0 && idx2 > idx1) {
                uint16_t     len = idx2 - idx1;
                ps_ptr<char> sAdv;
                sAdv.assign(ml.get() + idx1, len + 1);
                // info(*this, Audio::evt_info, "Adveritsement: {}", sAdv.get());
                uint8_t pos = 21;                                                              // remove "StreamTitle="
                if (sAdv[pos] == '\'') pos++;                                                  // remove leading  \'
                if (sAdv[strlen(sAdv.get()) - 1] == '\'') sAdv[strlen(sAdv.get()) - 1] = '\0'; // remove trailing \'
                info(*this, Audio::evt_info, "Advertisement: {}", sAdv.get() + pos);
            }
        }
        return;
    }
    if (!streamTitle.valid()) return;

    if (!m_streamTitle.equals(streamTitle)) {
        m_streamTitle.clone_from(streamTitle);
    } else {
        return; // is equal
    }

    if (m_streamTitle.starts_with("{\"")) { // maybe a json string
        // "{\"status\":0,\"error\":{\"info\":\"\\u042d\\u0442\\u043e \\u0440\\u0435\\u043a\\u043b\\u0430\\u043c\\u0430 \\u0438\\u043b\\u0438
        // \\u0434\\u0436\\u0438\\u043d\\u0433\\u043b\",\"code\":201},\"result\":\"\\u042d\\u0442\\u043e \\u0440\\u0435\\u043a\\u043b\\u0430\\u043c\\u0430 \\u0438\\u043b\\u0438
        // \\u0434\\u0436\\u0438\\u043d\\u0433\\u043b\"}\n0";
        ps_ptr<char> jsonIn;
        jsonIn.clone_from(m_streamTitle);
        jsonIn.truncate_at('\n'); // can be '{"status":1,"message":"Ok","result":"Ok","errorCode":0}\n0'
        if (!jsonIn.isJson()) return;
        int idx = jsonIn.index_of_icase("\"result\"");
        if (idx < 0) return;
        jsonIn.remove_before(idx + 10); // remove "result":
        jsonIn.truncate_at('"');        // remove after '"'    Ok","result":"Ok","errorCode":0} --> OK
        // AUDIO_LOG_INFO("jsonIn: {}", jsonIn.c_get());
        m_streamTitle.unicodeToUTF8(jsonIn.c_get());
    }

    info(*this, Audio::evt_streamtitle, "{}", m_streamTitle.c_get());
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::showCodecParams() {

    info(*this, Audio::evt_info, "Channels: {}", getChannels());
    info(*this, Audio::evt_info, "SampleRate (Hz): {}", getSampleRate());
    info(*this, Audio::evt_info, "BitsPerSample: {}", getBitsPerSample());

    if (m_codec == CODEC_AAC) {
        info(*this, Audio::evt_info, "{}", m_decoder->arg2()); // AAC Format
        uint8_t answ = m_decoder->val2();                      // SBR
        if (answ > 0 && answ < 4) {
            const char sbr[4][50] = {"without SBR", "upsampled SBR", "downsampled SBR", "no SBR used, but file is upsampled by a factor 2"};
            info(*this, Audio::evt_info, "Spectral band replication: {}", sbr[answ]);
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::findNextSync(uint8_t* data, size_t len) {
    // Mp3 and aac audio data are divided into frames. At the beginning of each frame there is a sync word.
    // The sync word is 0xFFF. This is followed by information about the structure of the frame.
    // Wav files have no frames
    // Return: 0 the synchronous word was found at position 0
    //         > 0 is the offset to the next sync word
    //         -1 the sync word was not found within the block with the length len

    m_fnsy.nextSync = 0;
    if (InBuff.bufferFilled() == 0) {
        AUDIO_LOG_WARN("no more data available");
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        return -1;
    }
    if (m_codec == CODEC_WAV) {
        m_f_playing = true;
        m_fnsy.nextSync = 0;
    }
    if (m_codec == CODEC_MP3) {
        m_fnsy.nextSync = m_decoder->findSyncWord(data, (int32_t)len);
        if (m_fnsy.nextSync == -1) return len; // syncword not found, search next block
        m_decoder->clear();
    }
    if (m_codec == CODEC_AAC) { m_fnsy.nextSync = m_decoder->findSyncWord(data, (int32_t)len); }
    if (m_codec == CODEC_M4A) {
        if (!m_M4A_chConfig) m_M4A_chConfig = 2; // guard
        if (!m_M4A_sampleRate) m_M4A_sampleRate = 44100;
        if (!m_M4A_objectType) m_M4A_objectType = 2;
        m_decoder->setRawBlockParams(m_M4A_chConfig, m_M4A_sampleRate, 0, m_M4A_objectType, 0);
        m_f_playing = true;
        m_fnsy.nextSync = 0;
    }
    if (m_codec == CODEC_FLAC) {
        m_fnsy.nextSync = m_decoder->findSyncWord(data, (int32_t)len);
        if (m_fnsy.nextSync == -1) return len; // OggS not found, search next block
    }
    if (m_codec == CODEC_OPUS) {
        m_fnsy.nextSync = m_decoder->findSyncWord(data, (int32_t)len);
        if (m_fnsy.nextSync == -1) return len; // OggS not found, search next block
    }
    if (m_codec == CODEC_VORBIS) {
        m_fnsy.nextSync = m_decoder->findSyncWord(data, len);
        if (m_fnsy.nextSync == -1) return len; // OggS not found, search next block
    }
    if (m_fnsy.nextSync == -1) {
        if (m_fnsy.swnf == 0)
            info(*this, Audio::evt_info, "syncword not found");
        else {
            m_fnsy.swnf++; // syncword not found counter, can be multimediadata
        }
    }
    if (m_fnsy.nextSync == 0) {
        if (m_fnsy.swnf) {
            info(*this, Audio::evt_info, "syncword not found {} times", m_fnsy.swnf);
            m_fnsy.swnf = 0;
        } else {
            info(*this, Audio::evt_info, "syncword found at pos 0");
            m_f_decode_ready = true;
        }
    }
    if (m_fnsy.nextSync > 0) { info(*this, Audio::evt_info, "syncword found at pos {}", m_fnsy.nextSync); }
    return m_fnsy.nextSync;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setDecoderItems() {
    setChannels(m_decoder->getChannels());
    setSampleRate(m_decoder->getSampleRate());
    setBitsPerSample(m_decoder->getBitsPerSample());

    if (m_decoder->arg1()) info(*this, Audio::evt_info, "{}", m_decoder->arg1());
    if (m_decoder->getAudioDataStart() > 0) { // only flac-ogg, native flac sets audioDataStart in readFlacHeader()
        m_audioDataStart = m_decoder->getAudioDataStart();
    }
    if (isFile() && m_audioDataSize > 0) {
        if (m_audioDataSize == m_audioFileSize) { m_audioDataSize = m_audioFileSize - m_audioDataStart; }
        info(*this, Audio::evt_info, "Audio-Length: {}", m_audioDataSize);
    }
    info(*this, Audio::evt_info, "Audio-Data-Start: {}", m_audioDataStart);

    if (getBitsPerSample() != 8 && getBitsPerSample() != 16 && getBitsPerSample() != 24 && getBitsPerSample() != 32) {
        AUDIO_LOG_ERROR("Bits per sample must be 8, 16, 24 or 32 found {}", getBitsPerSample());
        m_f_stopRequested = true; // this is the decoding task: stopSong() here would close the connection under a loop() that is reading from it
        return;
    }

    if (getChannels() != 1 && getChannels() != 2) {
        AUDIO_LOG_ERROR("Num of channels must be 1 or 2, found {}", getChannels());
        m_f_stopRequested = true; // this is the decoding task: stopSong() here would close the connection under a loop() that is reading from it
        return;
    }
    showCodecParams();

    // complete file items
    if (isFile() && !m_audio_file_duration) {
        if (m_lastGranulePosition && m_audioFileSize && m_i2s_items.sampleRate) {
            m_audio_file_duration = (uint32_t)(m_lastGranulePosition / m_i2s_items.sampleRate);
            m_total_samples_in_file = m_lastGranulePosition;
        }

        if (m_codec == CODEC_FLAC && m_decoder->getAudioFileDuration()) { // BITSTREAMINFO FLAC/OGG
            m_audio_file_duration = m_decoder->getAudioFileDuration();
        }
    }

    if (m_audio_file_duration) {
        if (!m_nominal_bitrate) m_nominal_bitrate = (m_audioDataSize * 8) / m_audio_file_duration;
        if (!m_total_samples_in_file) m_total_samples_in_file = m_audio_file_duration * m_i2s_items.sampleRate;
    }

    if (m_nominal_bitrate) info(*this, Audio::evt_bitrate, "{}", m_nominal_bitrate);
    if (m_audio_file_duration) info(*this, Audio::evt_info, "Duration (s): {}", m_audio_file_duration);
    if (m_total_samples_in_file) info(*this, Audio::evt_info, "Total samples in file: {}", m_total_samples_in_file);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::decodeError(int8_t res, uint8_t* data, int32_t bytesDecoded) {

    if (m_codec == CODEC_AAC && res == -21) { // mono <-> stereo change
        //  According to the specification, the channel configuration is transferred in the first ADTS header and no longer changes in the entire
        //  stream. Some streams send short mono blocks in a stereo stream. e.g. http://mp3.ffh.de/ffhchannels/soundtrack.aac
        //  This triggers error -21 because the faad2 decoder cannot switch automatically.
        // m_sbyt.channels = 0;
        if ((data[0] == 0xFF) || ((data[1] & 0xF0) == 0xF0)) {
            int channel_config = ((data[2] & 0x01) << 2) | ((data[3] & 0xC0) >> 6);
            if (channel_config != m_sbyt.channels) {
                m_sbyt.channels = channel_config;
                info(*this, Audio::evt_info, "AAC channel config changed to {}", m_sbyt.channels);
            }
        }
        m_decoder->reset();
        m_decoder->init(m_outbuffSize);
        return 0;
    }
    if (m_codec == CODEC_MP3) {
        if (res == MP3Decoder::MP3_NEED_RESTART) {
            info(*this, Audio::evt_info, "Network error");
            m_f_restartRequested = true; // this is the decoding task: loop() reconnects, it may be reading from the connection right now
            return 0;
        }
    }

    if (m_codec == CODEC_FLAC) {
        for (int i = 0; i < 10; i++) { printf("0x%02X ", data[i]); }
        printf("\n");
        if (res == FlacDecoder::FLAC_STOP) {
            info(*this, Audio::evt_info, "FLAC stopped");
            m_f_stopRequested = true; // this is the decoding task: loop() stops the stream
            return 0;
        }
    }

    if (res == -100) {            // all oher decoder
        m_f_stopRequested = true; // this is the decoding task: loop() stops the stream
        return 0;
    } // serious error, e.g. decoder could not be initialized

    m_f_playing = false;             // seek for new syncword
    if (bytesDecoded == 0) return 1; // skip one byte and seek for the next sync word
    return bytesDecoded;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::decodeContinue(int8_t res, uint8_t* data, int32_t bytesDecoded, int32_t* bytesLeft) {
    // if(m_codec == CODEC_MP3){   if(res == MAD_ERROR_CONTINUE)    return bytesDecoded;} // nothing to play, mybe eof
    if (m_codec == CODEC_AAC) {
        if (res == AACDecoder::AAC_ID3_HDR) {
            uint32_t size = ((data[6 + bytesDecoded] & 0x7F) << 21) | ((data[7 + bytesDecoded] & 0x7F) << 14) | ((data[8 + bytesDecoded] & 0x7F) << 7) | (data[9 + bytesDecoded] & 0x7F);
            size += 10; // skip payload
            return bytesDecoded + size;
            if (bytesDecoded > *bytesLeft) AUDIO_LOG_ERROR("AAC input data too small bytesDecoded {} > bytesLeft {}", bytesDecoded, *bytesLeft);
        }
    }

    if (m_codec == CODEC_FLAC) {
        if (res == FlacDecoder::FLAC_PARSE_OGG_DONE) return bytesDecoded;
        if (res == FlacDecoder::FLAC_CONTINUE) return bytesDecoded;
        if (res == FlacDecoder::FLAC_DECODE_FRAMES_LOOP) return bytesDecoded;
        if (res == FlacDecoder::FLAC_END) return bytesDecoded;
    } // nothing to play
    if (m_codec == CODEC_OPUS) {
        if (res == OpusDecoder::OPUS_PARSE_OGG_DONE) return bytesDecoded;
        if (res == OpusDecoder::OPUS_LAST_PAGE) return bytesDecoded;
        if (res == OpusDecoder::OPUS_CONTINUE) return bytesDecoded;
        if (res == OpusDecoder::OPUS_END) return bytesDecoded;
    } // nothing to play
    if (m_codec == CODEC_VORBIS) {
        if (res == VorbisDecoder::VORBIS_PARSE_OGG_DONE) return bytesDecoded;
        if (res == VorbisDecoder::VORBIS_COMMENT_DONE) return bytesDecoded;
        if (res == VorbisDecoder::VORBIS_CONTINUE) return bytesDecoded;
        if (res == VorbisDecoder::VORBIS_COMMENT_NEED_MORE) return bytesDecoded;
    } // nothing to play
    if (m_codec == CODEC_MP3) {
        if (res == MP3Decoder::MP3_NEXT_FRAME) return bytesDecoded;
    }
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::sendBytes(uint8_t* data, size_t len) {
    if (!m_f_running) return 0;   // guard
    if (!m_decoder) return 0;     // guard
    if (m_validSamples) return 0; // guard

    int                   res = 0;
    int                   bytesDecoded = 0;
    const char*           st = NULL;
    std::vector<uint32_t> vec;
    uint16_t              samples_out = 0;

    m_sbyt.bytesLeft = 0;
    m_sbyt.nextSync = 0;

    // m_codec is CODEC_NONE from the response header of a playlist until the playlist is parsed. During a reload of a playing HLS
    // stream the segments already received are decoded on with the stream's codec (same rule as parsePlaylist_M3U8()).
    uint8_t codec = m_codec;
    if (codec == CODEC_NONE && m_playlistFormat == FORMAT_M3U8) {
        if (!m_f_m3u8data || !m_f_playing) return 0; // first playlist load, or a sync search that needs the codec: wait
        codec = (m_m3u8Codec == CODEC_MP3) ? CODEC_MP3 : CODEC_AAC;
    }

    if (!m_f_playing) {
        if (!len) return 0;
        m_sbyt.channels = 2; // assume aac stereo
        m_sbyt.isPS = 0;
        m_sbyt.nextSync = findNextSync(data, len);
        if (m_sbyt.nextSync < 0) return len; // no syncword found
        if (m_sbyt.nextSync == 0) { m_f_playing = true; }
        if (m_sbyt.nextSync > 0) return m_sbyt.nextSync;
    }
    // m_f_playing is true at this pos

    m_sbyt.bytesLeft = len;

    if (!m_f_decode_ready) return 0; // find sync first

    //-----------------------------------------------------------------
    res = m_decoder->decode(data, &m_sbyt.bytesLeft, m_outBuff.get());
    bytesDecoded = len - m_sbyt.bytesLeft;
    //-----------------------------------------------------------------

    // res - possible values are:
    //          0: okay, no error
    //        >= 100: the decoder needs more data
    //        < 0: there has been an error
    //       -100: serious error, stop song

    if (res < 0) { return decodeError(res, data, bytesDecoded); }                        // Error, skip the frame...
    if (res > 99) { return decodeContinue(res, data, bytesDecoded, &m_sbyt.bytesLeft); } // decoder needs more data...

    if ((bytesDecoded == 0) && (!m_f_ogg)) { // unlikely framesize, exept OGG decodes lastSegmentTable
        info(*this, Audio::evt_info, "framesize is 0, start decoding again");
        m_f_playing = false; // seek for new syncword
        // we're here because there was a wrong sync word so skip one byte and seek for the next
        return 1;
    }
    // status: bytesDecoded > 0 and res >= 0

    switch (codec) {
        case CODEC_WAV: m_validSamples = m_decoder->getOutputSamples(); break;
        case CODEC_MP3: m_validSamples = m_decoder->getOutputSamples(); break;
        case CODEC_AAC:
            m_validSamples = m_decoder->getOutputSamples() / getChannels();
            if (!m_sbyt.isPS && m_decoder->val1()) { // only change 0 -> 1
                m_sbyt.isPS = 1;
                info(*this, Audio::evt_info, "Parametric Stereo");
            } else
                m_sbyt.isPS = m_decoder->val1();
            break;
        case CODEC_M4A: m_validSamples = m_decoder->getOutputSamples() / getChannels(); break;
        case CODEC_FLAC:
            m_validSamples = m_decoder->getOutputSamples();
            st = m_decoder->getStreamTitle();
            if (st) { info(*this, Audio::evt_streamtitle, "{}", st); }
            vec = m_decoder->getMetadataBlockPicture();
            if (vec.size() > 0) { // get blockpic data
                if (m_sbyt.f_getCoverImageOnce) {
                    m_sbyt.f_getCoverImageOnce = false;
                    // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                    // AUDIO_LOG_INFO("ogg metadata blockpicture found:");
                    // for(int i = 0; i < vec.size(); i += 2) { AUDIO_LOG_INFO("segment {:02}, pos {:07}, len {:05}", i / 2, vec[i], vec[i + 1]); }
                    // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                    info(*this, Audio::evt_image, vec);
                }
            }
            break;
        case CODEC_OPUS:
            m_validSamples = m_decoder->getOutputSamples();
            st = m_decoder->getStreamTitle();
            if (st) { info(*this, Audio::evt_streamtitle, st); }
            vec = m_decoder->getMetadataBlockPicture();
            if (vec.size() > 0) { // get blockpic data
                // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                // AUDIO_LOG_INFO("ogg metadata blockpicture found:");
                // for(int i = 0; i < vec.size(); i += 2) { AUDIO_LOG_INFO("segment {:02}, pos {:07}, len {:05}", i / 2, vec[i], vec[i + 1]); }
                // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                info(*this, Audio::evt_image, vec);
            }
            if (m_decoder->arg1()) {
                if (m_sbyt.opus_mode != m_decoder->arg1()) {
                    info(*this, Audio::evt_info, m_decoder->arg1());
                    m_sbyt.opus_mode = m_decoder->arg1();
                }
            }
            break;

        case CODEC_VORBIS:
            m_validSamples = m_decoder->getOutputSamples();
            st = m_decoder->getStreamTitle();
            if (st) { info(*this, Audio::evt_streamtitle, st); }
            vec = m_decoder->getMetadataBlockPicture();
            if (vec.size() > 0) { // get blockpic data
                // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                // AUDIO_LOG_INFO("ogg metadata blockpicture found:");
                // for(int i = 0; i < vec.size(); i += 2) { AUDIO_LOG_INFO("segment {:02}, pos {:07}, len {:05}", i / 2, vec[i], vec[i + 1]); }
                // AUDIO_LOG_INFO("---------------------------------------------------------------------------");
                info(*this, Audio::evt_image, vec);
            }
            break;
    }
    if (m_sbyt.f_setDecodeParamsOnce && m_validSamples) {
        m_sbyt.f_setDecodeParamsOnce = false;
        setDecoderItems();
        if (m_f_stopRequested) { // setDecoderItems() has refused the stream
            m_validSamples = 0;
            return 0;
        }
    }
    samples_out = m_validSamples;

    if (m_validSamples) {
        m_decodedSamples += m_validSamples;
        calculateAudioTime(bytesDecoded, samples_out);
        m_caSa.resampled = false; // newly decoded frame
        cacheSamples();
    }
    if (SamplesBuff.bufferFilled()) { playChunk(); }
    return bytesDecoded;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::calculate_average_bitrate(uint64_t sum_bytes_in, uint64_t sum_samples) {

    if (sum_samples) m_cab.average_bitrate = sum_bytes_in * 8 * m_i2s_items.sampleRate / sum_samples;

    int32_t diff = m_cab.average_bitrate - m_cab.oldAvrBitrate;
    m_cab.oldAvrBitrate = m_cab.average_bitrate;
    if (abs(diff) < 100) m_cab.brCounter++;
    // if(m_cab.brCounter % 100 == 0) AUDIO_LOG_DEBUG("avr bitrate {}", m_cab.average_bitrate);
    if (m_cab.brCounter > 10) {
        if (!m_cab.valid) {
            m_cab.valid = true;
            if (m_nominal_bitrate == 0) {
                info(*this, Audio::evt_bitrate, "{}", m_cab.average_bitrate);
                if (isFile()) {
                    uint32_t duration = round(((float)m_audioDataSize * 8 / m_cab.average_bitrate));
                    uint32_t total_samples = duration * m_i2s_items.sampleRate;
                    info(*this, Audio::evt_info, "Duration (s): {}", round(((float)m_audioDataSize * 8 / m_cab.average_bitrate)));
                    info(*this, Audio::evt_info, "Total samples in file: {}", total_samples);
                }
            }
        }
        return m_cab.average_bitrate;
    }
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::calculateAudioTime(uint16_t bytes_decoder_in, uint16_t samples_decoder_out) {

    m_cat.sum_bytes_in += bytes_decoder_in;
    m_cat.sum_samples += samples_decoder_out;
    m_samples_since_start += samples_decoder_out;

    m_avr_bitrate = calculate_average_bitrate(m_cat.sum_bytes_in, m_cat.sum_samples);
    if (m_avr_bitrate && m_audioDataSize && isFile()) {
        m_avr_file_duration = round(((float)m_audioDataSize * 8 / m_avr_bitrate));
        m_avr_samples_in_file = m_avr_file_duration * m_i2s_items.sampleRate;
    }
    m_audioCurrentTime = m_samples_since_start / m_i2s_items.sampleRate;

    if (m_f_haveNewFilePos) {
        m_f_haveNewFilePos = 0;
        if (getBitRate() && isFile()) {
            m_cat.syltIdx = 0;
            if (m_syltLines.size()) {
                while (m_cat.syltIdx < m_syltLines.size()) {
                    if (m_audioCurrentTime * 1000 < m_syltTimeStamp[m_cat.syltIdx]) break;
                    m_cat.syltIdx++;
                }
                if (m_cat.syltIdx) m_cat.syltIdx--;
            }
        }
    }

    if (m_syltLines.size()) {
        //  AUDIO_LOG_INFO("{}", audioCurrentTime * 1000); // ms
        if (m_cat.syltIdx >= m_syltLines.size()) return;
        if (m_audioCurrentTime * 1000 > m_syltTimeStamp[m_cat.syltIdx]) {
            info(*this, Audio::evt_lyrics, "{}", m_syltLines[m_cat.syltIdx].c_get());
            m_cat.syltIdx++;
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::i2s_config() {
    esp_err_t result = ESP_OK;
    // -------- I2S configuration -------------------------------------------------------------------------------------------
    memset(&m_i2s_chan_cfg, 0, sizeof(i2s_chan_config_t));
#if (ESP_IDF_VERSION_MAJOR < 6)
    m_i2s_chan_cfg.id = (i2s_port_t)m_i2s_items.i2s_num; // I2S_NUM_AUTO, I2S_NUM_0, I2S_NUM_1
#else
    m_i2s_chan_cfg.id = m_i2s_items.i2s_num; // I2S_NUM_AUTO, I2S_NUM_0, I2S_NUM_1
#endif
    m_i2s_chan_cfg.role = I2S_ROLE_MASTER;                 // I2S controller master role, bclk and lrc signal will be set to output
    m_i2s_chan_cfg.dma_desc_num = settings.DMA_DESC_NUM;   // number of DMA buffer
    m_i2s_chan_cfg.dma_frame_num = settings.DMA_FRAME_NUM; // I2S frame number in one DMA buffer.
    m_i2s_chan_cfg.auto_clear = true;                      // i2s will always send zero automatically if no data to send
    m_i2s_chan_cfg.allow_pd = false;
    m_i2s_chan_cfg.intr_priority = 2;
    result = i2s_new_channel(&m_i2s_chan_cfg, &m_i2s_tx_handle, NULL);
    if (result != ESP_OK) { // ESP_ERR_INVALID_ARG?
        AUDIO_LOG_ERROR("I2S channel: invalid argument");
        return false;
    }

    memset(&m_i2s_std_cfg, 0, sizeof(i2s_std_config_t));
    m_i2s_std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO); // Set to enable bit shift in Philips mode
    m_i2s_std_cfg.gpio_cfg.bclk = I2S_GPIO_UNUSED;                                                                // BCLK, Assignment in setPinout()
    m_i2s_std_cfg.gpio_cfg.din = I2S_GPIO_UNUSED;                                                                 // not used
    m_i2s_std_cfg.gpio_cfg.dout = I2S_GPIO_UNUSED;                                                                // DOUT, Assignment in setPinout()
    m_i2s_std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;                                                                // MCLK, Assignment in setPinout()
    m_i2s_std_cfg.gpio_cfg.ws = I2S_GPIO_UNUSED;                                                                  // LRC,  Assignment in setPinout()
    m_i2s_std_cfg.gpio_cfg.invert_flags.mclk_inv = false;
    m_i2s_std_cfg.gpio_cfg.invert_flags.bclk_inv = false;
    m_i2s_std_cfg.gpio_cfg.invert_flags.ws_inv = false;
    m_i2s_std_cfg.clk_cfg.sample_rate_hz = m_i2s_items.sampleRate;
    m_i2s_std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    m_i2s_std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    result = i2s_channel_init_std_mode(m_i2s_tx_handle, &m_i2s_std_cfg);
    if (result != ESP_OK) {
        if (result == ESP_ERR_INVALID_ARG) AUDIO_LOG_ERROR("invalid i2s configuration or i2s not standard mode");
        if (result == ESP_ERR_INVALID_STATE) AUDIO_LOG_ERROR("This i2s channel is not initialized or not stopped");
        return false;
    }
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setPinout(uint8_t BCLK, uint8_t LRC, uint8_t DOUT, int8_t MCLK) {

    i2s_std_gpio_config_t gpio_cfg = {};
    bool                  result = i2s_config();
    uint32_t              vu_delay_frames = 0;

    i2s_event_callbacks_t cbs = {};
    cbs.on_sent = i2s_tx_sent_callback;
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(m_i2s_tx_handle, &cbs, this));

    gpio_cfg.bclk = (gpio_num_t)BCLK;
    gpio_cfg.din = (gpio_num_t)I2S_GPIO_UNUSED;
    gpio_cfg.dout = (gpio_num_t)DOUT;
    gpio_cfg.mclk = (gpio_num_t)MCLK;
    gpio_cfg.ws = (gpio_num_t)LRC;

#if (ESP_IDF_VERSION_MAJOR < 5)
    AUDIO_LOG_ERROR("IDF Version must be 5.0.0 or higher!");
    result = false;
    goto exit;
#endif

    m_work_words = settings.DMA_FRAME_NUM * 2;
    SamplesBuff.setBufsize(128 * settings.DMA_FRAME_NUM); // must be a multiple of DMA_FRAME_NUM
    if (SamplesBuff.init() == 0) {
        AUDIO_LOG_ERROR("RingBuffer allocation failed");
        result = false;
        goto exit;
    }

    m_outBuff.alloc_array(m_outbuffSize, "m_outBuff");
    m_resamplesBuff.alloc_array(m_resamplesBuffSize, "m_resamplesBuff");
    m_i2sWorkBuff.alloc_array(m_work_words, "i2sWorkBuff");
    m_metadataBuff.alloc(4096 + 1, "m_metadataBuff");   // max 4096 + 1 for null terminator, just to make library code 'safe'
    m_httpRespHdrBuff.alloc(4096, "m_httpRespHdrBuff"); // enough space to store http response header

    if (!m_outBuff.valid() || !m_resamplesBuff.valid() || !m_i2sWorkBuff.valid() || !m_metadataBuff.valid() || !m_httpRespHdrBuff.valid()) {
        result = false;
        goto exit;
    }

    I2Sstop();
    if (i2s_channel_reconfig_std_gpio(m_i2s_tx_handle, &gpio_cfg) != ESP_OK) {
        result = false;
        goto exit;
    }
    I2Sstart();

exit:

    calculateVolumeLimits(); // first init, vol = 21, vol_steps = 21
    startAudioTask();

    m_f_I2S_init = result;
    return m_f_I2S_init;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getFileSize() { // returns the size of webfile or local file
    if (!m_audiofile) {
        if (m_audioFileSize > 0) { return m_audioFileSize; }
        return 0;
    }
    return m_audiofile.size();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getAudioFileDuration() {
    if (m_audio_file_duration) return m_audio_file_duration;
    if (m_avr_file_duration) return m_avr_file_duration;
    return 0;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getAudioCurrentTime() { // return current time in seconds
    return m_audioCurrentTime;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getAudioFilePosition() {
    if (!m_f_stream) return 0;
    if ((m_dataMode != AUDIO_LOCALFILE) && (m_streamType != ST_WEBFILE)) {
        AUDIO_LOG_WARN("audio is not a file");
        return 0;
    }
    return m_audioFilePosition - inBufferFilled();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setAudioFilePosition(uint32_t pos) {
    if (!m_f_stream) return false; // stream ready?
    if (!isFile()) {
        AUDIO_LOG_WARN("audio is not a file");
        return false;
    }
    if ((m_streamType == ST_WEBFILE) && (!m_f_acceptRanges)) {
        AUDIO_LOG_WARN("server does not accept ranges");
        return false;
    }
    if (pos > m_audioDataStart + m_audioDataSize) {
        AUDIO_LOG_WARN("given position is too large");
        return false;
    }
    if (!getBitRate()) {
        AUDIO_LOG_WARN("bitrate is unknown");
        return false;
    }

    if (pos < m_audioDataStart) {
        AUDIO_LOG_WARN("set audiodatastart at {}", m_audioDataStart);
        pos = m_audioDataStart;
    }
    m_resumeFilePos = pos;

    /*   m_total_samples_in_file            m_samples_since_start
         -----------------------  =  ----------------------------------
            m_audioDataSize          m_resumeFilePos - m_audioDataStart                                                  */

    m_samples_since_start = (float)get_total_samples_in_file() * ((float)(m_resumeFilePos - m_audioDataStart) / m_audioDataSize);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setAudioPlayTime(uint16_t sec) {
    // e.g. setAudioPlayTime(300) sets the pointer at pos 5 min
    if ((m_dataMode != AUDIO_LOCALFILE) && (m_streamType != ST_WEBFILE)) return false; // guard
    if (!getBitRate()) return false;                                                   // guard
    if (!m_f_running) return false;                                                    // guard

    if (sec > getAudioFileDuration()) {
        AUDIO_LOG_WARN("setAudioPlayTime: {}s >= audioFileDuration: {}s -> stopSong", sec, getAudioFileDuration());
        stopSong();
        return false;
    }
    uint32_t filepos = m_audioDataStart + (getBitRate() * sec / 8);
    m_resumeFilePos = filepos;
    m_samples_since_start = (float)get_total_samples_in_file() * ((float)(m_resumeFilePos - m_audioDataStart) / m_audioDataSize);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setTimeOffset(int sec) { // fast forward or rewind the current position in seconds
    // info(*this, Audio::evt_info, "time offset {} sec", sec);
    if ((m_dataMode != AUDIO_LOCALFILE) && (m_streamType != ST_WEBFILE)) {
        AUDIO_LOG_WARN("{}", "not a file");
        return false;
    } // guard
    if (!getBitRate()) return false; // guard
    if (!m_f_running) return false;  // guard

    int32_t newTime = getAudioCurrentTime() + sec;
    if (newTime < 0) newTime = 0;
    if (newTime > getAudioFileDuration()) {
        stopSong();
        return true;
    }

    uint32_t oneSec = getBitRate() / 8; // bytes decoded in one sec
    int32_t  offset = oneSec * sec;     // bytes to be wind/rewind
    int32_t  pos = m_audioFilePosition - inBufferFilled();
    pos += offset;
    // Rewinding by more seconds than have already elapsed (e.g. seeking backwards near the start
    // of the track) can push pos below m_audioDataStart. Without this clamp, m_resumeFilePos ends
    // up smaller than m_audioDataStart, and (m_resumeFilePos - m_audioDataStart) below underflows
    // (int32_t - uint32_t promotes to unsigned) to a huge value that corrupts m_samples_since_start and,
    // downstream, the reported playback position/duration. setAudioFilePosition() already guards
    // against this same case; setTimeOffset() needs the same floor.
    if (pos < (int32_t)m_audioDataStart) pos = m_audioDataStart;
    m_resumeFilePos = pos;
    m_samples_since_start = (float)get_total_samples_in_file() * ((float)(m_resumeFilePos - m_audioDataStart) / m_audioDataSize);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setVolumeSteps(uint8_t steps) {
    // clamp new steps
    uint8_t new_steps = std::max(steps, (uint8_t)21);
    uint8_t old_steps = m_audio_items.volume_steps;

    if (new_steps == old_steps) return;

    // ratio OLD → NEW
    float corr = (float)new_steps / (float)old_steps;

    // scale target volume
    float new_volume = (float)m_audio_items.volume * corr;

    // also scale the current volume (very important!)
    m_audio_items.cur_volume *= corr;

    // take over + clamp
    m_audio_items.volume_steps = new_steps;

    m_audio_items.volume = (uint8_t)lroundf(new_volume);
    if (m_audio_items.volume > new_steps) m_audio_items.volume = new_steps;

    if (m_audio_items.cur_volume > (float)new_steps) m_audio_items.cur_volume = (float)new_steps;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint8_t Audio::getVolumeSteps() {
    return m_audio_items.volume_steps;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setMute(bool mute) {
    m_audio_items.mute = mute;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::getMute() {
    if (m_audio_items.mute && m_audio_items.cur_volume == 0.0f) return true;
    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::audioFileRead() {
    int res = -1;
    if (m_dataMode == AUDIO_LOCALFILE) {
        res = m_audiofile.read();
        if (res >= 0) m_audioFilePosition++;
    } else {
        res = m_client->read();
        if (res >= 0) m_audioFilePosition++;
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::audioFileRead(uint16_t timeout_ms) {
    int32_t  res = -1;
    uint32_t start = millis();

    while (true) {
        res = audioFileRead();
        if (res >= 0) break;
        if (millis() - start > timeout_ms) {
            AUDIO_LOG_ERROR("timeout");
            return -1;
        }
        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::audioFileRead(uint8_t* buff, size_t len) {
    if (buff && len == 0) return 0; // nothing to do
    int32_t  readed_bytes = 0;
    uint32_t offset = 0;
    int      res = -1;

    // read len
    if (m_dataMode == AUDIO_LOCALFILE) {
        readed_bytes = m_audiofile.read(buff + offset, len);
        if (readed_bytes >= 0) {
            m_audioFilePosition += readed_bytes;
            len -= readed_bytes;
            offset += readed_bytes;
            res = offset;
        }
    } else {
        readed_bytes = m_client->read(buff + offset, len);
        if (readed_bytes > 0) {
            m_audioFilePosition += readed_bytes;
            len -= readed_bytes;
            offset += readed_bytes;
            res = offset;
        }
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::audioFileRead(uint8_t* buff, size_t len, uint16_t timeout_ms) {

    uint32_t start = millis();
    int32_t  bytes_has_read = 0;
    uint8_t  cnt = 0;
    while (bytes_has_read < len) {
        int32_t res = audioFileRead(buff + bytes_has_read, len - bytes_has_read);
        if (res <= 0) { vTaskDelay(10 / portTICK_PERIOD_MS); }
        if (res > 0) { bytes_has_read += res; }
        if (millis() - start > timeout_ms) {
            AUDIO_LOG_ERROR("timeout, len: {} != bytes_has_read: {}", len, bytes_has_read);
            return -1;
        }
        AUDIO_LOG_DEBUG("buffFillValue {}, res {}, bytes_has_read {}", len, res, bytes_has_read);
    }
    AUDIO_LOG_DEBUG("len: {} != bytes_has_read: {}", len, bytes_has_read);
    return bytes_has_read;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::audioFileSeek(uint32_t position, size_t len) {
    int32_t res = -1;

    if (m_dataMode == AUDIO_LOCALFILE) {
        uint32_t actualPos = m_audiofile.position(); // starts with 1
        if (actualPos != m_audioFilePosition) {
            AUDIO_LOG_DEBUG("actualPos != m_audioFilePosition {} != {}", actualPos, m_audioFilePosition);
            m_audioFilePosition = actualPos;
        }
        if (!m_audiofile) return -1;
        if (position > m_audiofile.size()) {
            AUDIO_LOG_WARN("position larger than size {} > {}", position, m_audiofile.size());
            position = m_audiofile.size();
        }
        bool r = m_audiofile.seek(position);
        m_audioFilePosition = m_audiofile.position();
        if (r == false) {
            AUDIO_LOG_ERROR("something went wrong");
            return -1;
        } else {
            return position;
        }
    } else {
        if (m_f_acceptRanges) {
            bool r;
            if (len == 0) len = UINT32_MAX;
            r = httpRange(position, len);
            if (r == false) {
                AUDIO_LOG_ERROR("http range request was not successful");
                return 0;
            }
            r = parseHttpRangeHeader();
            if (r == false) {
                AUDIO_LOG_ERROR("http range response was not successful");
                return 0;
            }
            m_audioFilePosition = position;
            m_rangeEndPos = position + m_audioFileSize; // content-length of this range
            return position;
        }
    }
    return res;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setSampleRate(uint32_t sampRate) {

    if (!sampRate) return false;
    if (sampRate < 16000) {
        AUDIO_LOG_WARN("Sample rate must not be smaller than 16kHz, found: {}", sampRate);
        // return false;
    }
    if (m_i2s_items.sampleRate != sampRate) {
        m_i2s_items.sampleRate = sampRate;
        reconfigI2S();
    }
    IIR_calculateCoefficients();
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getSampleRate() {
    return m_i2s_items.sampleRate;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setBitsPerSample(int bits) {
    if ((bits != 32) && (bits != 24) && (bits != 16) && (bits != 8)) return false;
    m_bitsPerSample = bits;
    return true;
}
uint8_t Audio::getBitsPerSample() {
    return m_bitsPerSample;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::setChannels(int ch) {
    m_channels = ch;
    return true;
}
uint8_t Audio::getChannels() {
    if (m_channels == 0) { // this should not happen! #209
        m_channels = 2;
    }
    return m_channels;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getBitRate() {
    if (m_nominal_bitrate) return m_nominal_bitrate;
    return m_avr_bitrate;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::get_total_samples_in_file() {
    if (!isFile()) return 0;
    if (m_total_samples_in_file) return m_total_samples_in_file;
    return m_avr_samples_in_file;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
uint64_t Audio::getLastGranulePosition(uint8_t codec) {
    if (codec != CODEC_OPUS && codec != CODEC_VORBIS && codec != CODEC_FLAC) return 0;
    if (m_audioFileSize == 0) { return 0; } // only files
    uint32_t     afp = m_audioFilePosition;
    uint64_t     granulePos = 0;
    ps_ptr<char> buff;
    buff.alloc(UINT16_MAX, "buff");

    int rangeStart = m_audioFileSize - UINT16_MAX - 1;
    audioFileSeek(rangeStart, UINT16_MAX);
    audioFileRead((uint8_t*)buff.get(), UINT16_MAX, 3000);

    int32_t pos = buff.last_special_index_of("OggS", UINT16_MAX);
    if (buff[pos + 5] & 0x04) { // is last page;
        for (int j = 0; j < 8; j++) { granulePos |= ((uint64_t)buff[pos + 6 + j] << (j * 8)); }
    }
    AUDIO_LOG_DEBUG("granulePos {}", granulePos);
    audioFileSeek(afp); // restore
    return granulePos;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setI2SCommFMT_LSB(bool commFMT) {
    // false: I2S communication format is by default I2S_COMM_FORMAT_I2S_MSB, right->left (AC101, PCM5102A)
    // true:  changed to I2S_COMM_FORMAT_I2S_LSB for some DACs (PT8211)
    //        Japanese or called LSBJ (Least Significant Bit Justified) format

    if (commFMT) {
        info(*this, Audio::evt_info, "commFMT = LSBJ (Least Significant Bit Justified)");
    } else {
        info(*this, Audio::evt_info, "commFMT = Philips");
    }
    m_i2s_items.commFMT = commFMT;
    reconfigI2S();
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::reconfigI2S() {

    i2s_channel_disable(m_i2s_tx_handle);

    if (m_i2s_items.commFMT) {
        m_i2s_std_cfg.slot_cfg = I2S_STD_MSB_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
    } else {
        m_i2s_std_cfg.slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO);
    }
    i2s_channel_reconfig_std_slot(m_i2s_tx_handle, &m_i2s_std_cfg.slot_cfg);

    if (m_output_sr) {
        m_resampler.phase = 0; // prepare resampler
        m_resampler.phaseStep = ((uint64_t)m_i2s_items.sampleRate << 32) / m_output_sr;
        m_resampler.g_lpCoeffs = makeButterworthLPF_Q31(m_i2s_items.sampleRate);
        m_resampler.lpLeft = {};
        m_resampler.lpRight = {};
        m_i2s_std_cfg.clk_cfg.sample_rate_hz = m_output_sr;
        AUDIO_LOG_DEBUG("output samplerate is {}", m_i2s_std_cfg.clk_cfg.sample_rate_hz);
    } else {
        m_i2s_std_cfg.clk_cfg.sample_rate_hz = m_i2s_items.sampleRate;
    }
    i2s_channel_reconfig_std_clock(m_i2s_tx_handle, &m_i2s_std_cfg.clk_cfg);
    m_dmaSentAtEnable = m_dmaSentDesc.load(std::memory_order_relaxed);
    i2s_channel_enable(m_i2s_tx_handle);
    m_dmaWritePending = false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::calculateVUlevel(int32_t* buff, size_t len) {

    auto newVal = [](uint8_t* display, uint8_t measured, uint8_t max, uint8_t attackStep, uint8_t releaseStep, uint8_t hold, uint8_t* tmpHold) -> void {
        if (measured > *display) { // attack
            *tmpHold = hold;
            *display = std::min<uint8_t>(std::min<uint16_t>(*display + attackStep, 255), max);
        } else { // release
            if (*tmpHold == 0) {
                uint8_t diff = *display - measured;
                *display -= std::min<uint8_t>(diff, releaseStep);
            } else {
                (*tmpHold)--;
            }
        }
    };

    // VU dynamics
    uint8_t bars_attack_step = settings.VU_BARS_ATTACK_STEP;   // bars rising steps
    uint8_t bars_release_step = settings.VU_BARS_RELEASE_STEP; // bars falling steps
    uint8_t peak_attack_step = settings.VU_PEAK_ATTACK_STEP;   // peak rising steps
    uint8_t peak_release_step = settings.VU_PEAK_RELEASE_STEP; // peak falling steps
    uint8_t bars_hold_cycles = settings.VU_BARS_HOLD_CYCLES;   // bars hold_cycles
    uint8_t peak_hold_cycles = settings.VU_PEAK_HOLD_CYCLES;   // peak hold_cycles

    //--------------------------------------------------------------------------------------------------
    // Initialization
    //--------------------------------------------------------------------------------------------------

    if (m_f_first_vu_call) {

        m_f_first_vu_call = false;

        m_vu_items.reset();

        //--------------------------------------------------------------------------
        // VU update period
        // DMA contains:   dma_desc_num * dma_frame_num, e.g. 16 * 256
        // We use half of the DMA buffer for one VU measurement window.
        //
        // Example:
        //     16 * 256 = 4096 samples
        //     VU window = 2048 samples
        //
        // At 44.1 kHz:
        //     2048 / 44100 = 46.44 ms
        //
        //--------------------------------------------------------------------------

        const size_t dmaSamples = static_cast<size_t>(m_i2s_chan_cfg.dma_desc_num) * static_cast<size_t>(m_i2s_chan_cfg.dma_frame_num);
        m_vu_items.samps_vu = static_cast<uint16_t>(dmaSamples / 2);

        //--------------------------------------------------------------------------
        // FIFO delay
        // DMA delay = 2 VU cycles
        // Therefore the FIFO needs two VU values of delay.
        //
        // +1 because the FIFO implementation needs one additional element.
        //--------------------------------------------------------------------------

        constexpr size_t VU_DELAY = 2;
        m_vu_items.delay_bars_left.calloc(VU_DELAY);
        m_vu_items.delay_bars_right.calloc(VU_DELAY);
        m_vu_items.delay_peak_left.calloc(VU_DELAY);
        m_vu_items.delay_peak_right.calloc(VU_DELAY);
        m_vu_items.delay_bars_left.fifo_reset();
        m_vu_items.delay_bars_right.fifo_reset();
        m_vu_items.delay_peak_left.fifo_reset();
        m_vu_items.delay_peak_right.fifo_reset();

        //--------------------------------------------------------------------------
        // Output vector
        //--------------------------------------------------------------------------
        m_vu_items.lrvec.clear();
        for (int i = 0; i < 4; i++) { m_vu_items.lrvec.push_back(0); }

        //--------------------------------------------------------------------------
        // VU compression curve
        //--------------------------------------------------------------------------
        m_vu_items.vuCurve.alloc(256, "vuCurve");

        for (int i = 0; i < 256; i++) {
            double x = i / 255.0;
            int    y = std::lround(255.0 * std::pow(x, 0.5));
            m_vu_items.vuCurve[i] = y;
        }
        // Send initial value
        info(*this, Audio::evt_vu, m_vu_items.lrvec);
    }

    //--------------------------------------------------------------------------------------------------
    // Audio data available
    //--------------------------------------------------------------------------------------------------

    if (m_decoder) {
        for (size_t i = 0; i < len / 2; i++) {

            // Always stereo
            uint8_t l = sampleToVU(buff[i * 2]);
            uint8_t r = sampleToVU(buff[i * 2 + 1]);

            // Accumulate average
            m_vu_items.sumL += l;
            m_vu_items.sumR += r;

            // Track peak within measurement window
            if (l > m_vu_items.maxLeft) { m_vu_items.maxLeft = l; }
            if (r > m_vu_items.maxRight) { m_vu_items.maxRight = r; }
            m_vu_items.samps_count++;

            //--------------------------------------------------------------------------
            // One VU measurement window complete
            //--------------------------------------------------------------------------
            if (m_vu_items.samps_count >= m_vu_items.samps_vu) {

                // Average level
                m_vu_items.measuredLeft = m_vu_items.sumL / m_vu_items.samps_count;
                m_vu_items.measuredRight = m_vu_items.sumR / m_vu_items.samps_count;

                //--------------------------------------------------------------------------
                // Bars
                //--------------------------------------------------------------------------
                newVal(&m_vu_items.displayLeft, m_vu_items.measuredLeft, m_vu_items.maxLeft, bars_attack_step, bars_release_step, bars_hold_cycles, &m_vu_items.barsHoldLeft_tmp);
                newVal(&m_vu_items.displayRight, m_vu_items.measuredRight, m_vu_items.maxRight, bars_attack_step, bars_release_step, bars_hold_cycles, &m_vu_items.barsHoldRight_tmp);

                //--------------------------------------------------------------------------
                // Peak
                //--------------------------------------------------------------------------
                newVal(&m_vu_items.peakLeft, m_vu_items.measuredLeft, m_vu_items.maxLeft, peak_attack_step, peak_release_step, peak_hold_cycles, &m_vu_items.peakHoldLeft_tmp);
                newVal(&m_vu_items.peakRight, m_vu_items.measuredRight, m_vu_items.maxRight, peak_attack_step, peak_release_step, peak_hold_cycles, &m_vu_items.peakHoldRight_tmp);

                //--------------------------------------------------------------------------
                // Delay output by two VU cycles
                //--------------------------------------------------------------------------
                m_vu_items.lrvec[0] = m_vu_items.vuCurve[m_vu_items.delay_bars_left.fifo(m_vu_items.displayLeft)];
                m_vu_items.lrvec[1] = m_vu_items.vuCurve[m_vu_items.delay_bars_right.fifo(m_vu_items.displayRight)];
                m_vu_items.lrvec[2] = m_vu_items.vuCurve[m_vu_items.delay_peak_left.fifo(m_vu_items.peakLeft)];
                m_vu_items.lrvec[3] = m_vu_items.vuCurve[m_vu_items.delay_peak_right.fifo(m_vu_items.peakRight)];

                info(*this, Audio::evt_vu, m_vu_items.lrvec);

                //--------------------------------------------------------------------------
                // Reset measurement window
                //--------------------------------------------------------------------------
                m_vu_items.sumL = 0;
                m_vu_items.sumR = 0;
                m_vu_items.maxLeft = 0;
                m_vu_items.maxRight = 0;
                m_vu_items.samps_count = 0;
            }
        }
        m_vu_items.is_down = false;
    }
    //--------------------------------------------------------------------------------------------------
    // No decoder -> let VU meter fall
    //--------------------------------------------------------------------------------------------------

    else {
        if (m_vu_items.lrvec.size() != 4) return; // init first
        if (m_vu_items.is_down) return;

        newVal(&m_vu_items.displayLeft, 0, 0, bars_attack_step, bars_release_step, bars_hold_cycles, &m_vu_items.barsHoldLeft_tmp);
        newVal(&m_vu_items.displayRight, 0, 0, bars_attack_step, bars_release_step, bars_hold_cycles, &m_vu_items.barsHoldRight_tmp);
        newVal(&m_vu_items.peakLeft, 0, 0, peak_attack_step, peak_release_step, peak_hold_cycles, &m_vu_items.peakHoldLeft_tmp);
        newVal(&m_vu_items.peakRight, 0, 0, peak_attack_step, peak_release_step, peak_hold_cycles, &m_vu_items.peakHoldRight_tmp);

        // Output
        m_vu_items.lrvec[0] = m_vu_items.vuCurve[m_vu_items.delay_bars_left.fifo(m_vu_items.displayLeft)];
        m_vu_items.lrvec[1] = m_vu_items.vuCurve[m_vu_items.delay_bars_right.fifo(m_vu_items.displayRight)];
        m_vu_items.lrvec[2] = m_vu_items.vuCurve[m_vu_items.delay_peak_left.fifo(m_vu_items.peakLeft)];
        m_vu_items.lrvec[3] = m_vu_items.vuCurve[m_vu_items.delay_peak_right.fifo(m_vu_items.peakRight)];

        info(*this, Audio::evt_vu, m_vu_items.lrvec);
        if (m_vu_items.lrvec[0] + m_vu_items.lrvec[1] + m_vu_items.lrvec[2] + m_vu_items.lrvec[3] == 0) m_vu_items.is_down = true;
        AUDIO_LOG_DEBUG("{}, {}, {}, {}", m_vu_items.lrvec[0], m_vu_items.lrvec[1], m_vu_items.lrvec[2], m_vu_items.lrvec[3]);
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setTone(float gainLowPass, float gainBandPass, float gainHighPass) {

    // gainLowPass   set between -12 ... +12 dB
    // gainBandPass  set between -12 ... +12 dB
    // gainHighPass  set between -12 ... +12 dB

    m_audio_items.gain_ls_db = fminf(fmaxf(gainLowPass, -12.0f), 12.0f);
    m_audio_items.gain_peq_db = fminf(fmaxf(gainBandPass, -12.0f), 12.0f);
    m_audio_items.gain_hs_db = fminf(fmaxf(gainHighPass, -12.0f), 12.0f);

    IIR_calculateCoefficients();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::forceMono(bool m) { // #100 mono option
    m_f_forceMono = m;          // false stereo, true mono
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setOutputSampleRate(OutputSR_t sr) { //
    if (sr == SR_44100) {
        m_output_sr = SR_44100; // output sr is always 44.1KHz
    } else if (sr == SR_48000) {
        m_output_sr = SR_48000; // output sr is always 48KHz
    } else {
        m_output_sr = SR_ORIGIN; // output sr is source sr
    }
    reconfigI2S();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setBalance(float balance) { // left -16.0dB ... 0dB ... -16.0dB right
    m_audio_items.balance = fminf(fmaxf(balance, -16.0f), 16.0f);
    calculateVolumeLimits();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setVolume(uint8_t volume, uint8_t curve) {

    m_audio_items.volume = std::min(volume, m_audio_items.volume_steps);

    // curve is obsolete
    calculateVolumeLimits();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::setVolumeCurve(VolumeCurveFn curve) {

    //  user defined curve, set it in youe code e.g. somewhere in setup()
    //  t is volume / steps; (range 0.0f … 1.0f)
    //  should return a value between -60.0[dB] and 0.0[dB]
    //  example:
    //  audio.setVolumeCurve([](float t) {
    //      return -60.0f + 60.0f * t * t;
    //  });

    m_volumeCurve = curve;
    calculateVolumeLimits();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint8_t Audio::getVolume() {
    return m_audio_items.volume;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::getI2sPort() {
    return m_i2s_items.i2s_num;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::gain_ramp() {
    static uint32_t t = millis();
    if (millis() - t < 50) { return; }
    t = millis();

    settings.VOL_FADING_SPEED = std::clamp(settings.VOL_FADING_SPEED, (uint8_t)1, (uint8_t)100);

    // Set a goal
    float target = m_audio_items.mute ? 0.0f : (float)m_audio_items.volume;

    // Start a new ramp if you want to reach a new target that differs from the previous one.
    if (target != m_audio_items.gainTarget) {

        m_audio_items.gainTarget = target;

        float diff = target - m_audio_items.cur_volume;

        m_audio_items.gainCounter = settings.VOL_FADING_SPEED;
        m_audio_items.gainStep = diff / (float)m_audio_items.gainCounter;
    }

    // Execute the ramp
    if (m_audio_items.gainCounter > 0) {
        m_audio_items.cur_volume += m_audio_items.gainStep;

        if (--m_audio_items.gainCounter == 0) { m_audio_items.cur_volume = m_audio_items.gainTarget; }
        AUDIO_LOG_DEBUG("currVol {}", m_audio_items.cur_volume);
        calculateVolumeLimits();
    }
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::calculateVolumeLimits() { // is calculated when the volume or balance changes

    constexpr float BALANCE_DB = -16.0f;
    constexpr float MIN_DB = -60.0f; // quiet
    constexpr float MAX_DB = 0.0f;   // full level

    auto volumeToLinear = [&](float volume, uint8_t steps) {
        if (volume <= 0.0f) {
            return 0.0f; // real silence
        }

        float t = volume / (float)steps; // 0.0f … 1.0f
        t = fminf(fmaxf(t, 0.0f), 1.0f);

        //    float dB = MIN_DB + t * (MAX_DB - MIN_DB);
        float dB = m_volumeCurve ? m_volumeCurve(t) : (-112.0f * t * t * t + 172.0f * t * t + MIN_DB);
        dB = fminf(fmaxf(dB, MIN_DB), MAX_DB);

        return powf(10.0f, dB / 20.0f);
    };

    float vol = volumeToLinear(m_audio_items.cur_volume, m_audio_items.volume_steps);

    float l_db = 0.0f;
    float r_db = 0.0f;

    if (m_audio_items.balance > 0.0f) { // emphasize on the right → quieter on the left
        l_db = BALANCE_DB * ((float)m_audio_items.balance / 16.0f);
    } else if (m_audio_items.balance < 0.0f) { // emphasize on the left → quieter on the right
        r_db = BALANCE_DB * ((float)-m_audio_items.balance / 16.0f);
    }

    m_audio_items.limiter[LEFTCHANNEL] = vol * powf(10.0f, l_db / 20.0f);
    m_audio_items.limiter[RIGHTCHANNEL] = vol * powf(10.0f, r_db / 20.0f);
    AUDIO_LOG_DEBUG("m_limiter[LEFTCHANNEL] {}, m_limiter[RIGHTCHANNEL] {}", m_audio_items.limiter[LEFTCHANNEL], m_audio_items.limiter[RIGHTCHANNEL]);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::calculateSpectrum(int32_t* buff, size_t len) {
    /*
                | Area (Hz)    | Title
          ------+--------------+-----------
          0     | 86…172       | 125 Hz
          1     | 258…344      | 300 Hz
          2     | 430…602      | 500 Hz
          3     | 689…947      | 800 Hz
          4     | 1033…1378    | 1.2 kHz
          5     | 1464…1981    | 1.7 kHz
          6     | 2067…2756    | 2.4 kHz
          7     | 2842…3789    | 3.3 kHz
          8     | 3875…5167    | 4.5 kHz
          9     | 5253…6890    | 6.0 kHz
          10    | 6976…8957    | 8 kHz
          11    | 9043…11357   | 10 kHz
          12    | 11444…14118  | 13 kHz
          13    | 14205…17222  | 16 kHz
          14    | 17308…19638  | 18 kHz
          15    | 19724…21964  | 20 kHz (not used becouse NYQUIST bounds!)
    */
    struct FFTBand {
        uint16_t firstBin;
        uint16_t lastBin;
        float    invCount;
    };
    const FFTBand fftBands[16] = {{1, 1, 0.10f / 1.0f},     {3, 3, 0.2f / 1.0f},      {5, 7, 0.30f / 3.0f},     {8, 11, 0.40f / 4.0f},   {12, 16, 0.50f / 5.0f},  {17, 23, 0.70f / 7.0f},
                                  {24, 32, 1.0f / 9.0f},    {33, 44, 1.0f / 12.0f},   {45, 60, 1.0f / 16.0f},   {61, 80, 1.0f / 20.0f},  {81, 104, 1.1f / 24.0f}, {105, 132, 1.2f / 28.0f},
                                  {133, 164, 1.3f / 32.0f}, {165, 200, 1.4f / 36.0f}, {201, 228, 1.5f / 28.0f}, {229, 255, 1.6f / 27.0f}};

    auto newVal = [](uint32_t* display, uint32_t measured, uint8_t attackStep, uint8_t releaseStep, uint8_t hold, uint8_t* tmpHold) -> void {
        if (measured > *display) { // attack
            *tmpHold = hold;
            *display = std::min<uint32_t>(*display + attackStep, measured);
        } else { // release
            if (*tmpHold == 0) {
                uint32_t diff = *display - measured;
                *display -= std::min<uint32_t>(diff, releaseStep);
            } else {
                (*tmpHold)--;
            }
        }
    };

    const uint16_t  NUM_BANDS = 15;
    constexpr float DB_MIN = 90.0f;
    constexpr float DB_MAX = 120.0f;

    if (m_f_first_fft_call) {
        m_f_first_fft_call = false;
        m_fft_items.count = 0;

        //--------------------------------------------------------------------------
        // Spectrum update interval
        //
        // One output every half DMA buffer.
        //
        // 16 * 256 = 4096 samples
        // 4096 / 2 = 2048 samples
        // 2048 / 44100 = 46.44 ms
        //--------------------------------------------------------------------------
        const size_t dmaSamples = static_cast<size_t>(m_i2s_chan_cfg.dma_desc_num) * static_cast<size_t>(m_i2s_chan_cfg.dma_frame_num);
        m_fft_items.samps_x_ms = static_cast<uint16_t>(dmaSamples / 2);

        //--------------------------------------------------------------------------
        // Sample buffer
        //--------------------------------------------------------------------------

        if (!m_fft_items.samples_buffer.valid()) { m_fft_items.samples_buffer.alloc_array(m_fft_items.FFT_SIZE, "samples_buffer"); }
        m_fft_items.samples_buffer.clear();
        m_fft_items.samples_buffer_index = 0;

        //--------------------------------------------------------------------------
        // Hann window
        //--------------------------------------------------------------------------

        if (!m_fft_items.window.valid()) {
            const double pi = 3.1415926535897932384626433832795;
            m_fft_items.window.alloc_array(m_fft_items.FFT_SIZE, "fft_window");
            for (uint16_t i = 0; i < m_fft_items.FFT_SIZE; i++) { m_fft_items.window[i] = 0.5f * (1.0f - cosf(2.0f * pi * i / (m_fft_items.FFT_SIZE - 1))); }
        }

        //--------------------------------------------------------------------------
        // FFT input
        //--------------------------------------------------------------------------

        if (!m_fft_items.fft_in.valid()) { m_fft_items.fft_in.alloc_array(m_fft_items.FFT_SIZE * 2, "fft_in"); }

        //--------------------------------------------------------------------------
        // Spectrum
        //--------------------------------------------------------------------------

        if (!m_fft_items.spectrum.valid()) { m_fft_items.spectrum.alloc_array(m_fft_items.NUM_BANDS, "spectrum"); }
        m_fft_items.fft_in.clear();
        m_fft_items.spectrum.clear();

        //--------------------------------------------------------------------------
        // Vectors
        //--------------------------------------------------------------------------

        m_fft_items.measured_vec.clear();
        m_fft_items.display_vec.clear();
        m_fft_items.peak_vec.clear();
        m_fft_items.bars_hold_vec.clear();
        m_fft_items.peak_hold_vec.clear();
        m_fft_items.delay_display_vec.clear();
        m_fft_items.delay_peak_vec.clear();
        m_fft_items.delayed_display_vec.clear();
        m_fft_items.delayed_peak_vec.clear();

        for (int i = 0; i < m_fft_items.NUM_BANDS; i++) {
            m_fft_items.measured_vec.push_back(0);
            m_fft_items.display_vec.push_back(0);
            m_fft_items.peak_vec.push_back(0);
            m_fft_items.bars_hold_vec.push_back(0);
            m_fft_items.peak_hold_vec.push_back(0);
            m_fft_items.delayed_display_vec.push_back(0);
            m_fft_items.delayed_peak_vec.push_back(0);
        }

        //--------------------------------------------------------------------------
        // Spectrum delay
        //--------------------------------------------------------------------------
        constexpr size_t FFT_DELAY = 2;

        for (int i = 0; i < m_fft_items.NUM_BANDS; i++) {
            ps_ptr<uint8_t> displayDelay;
            displayDelay.calloc(FFT_DELAY, nullptr, false);
            displayDelay.fifo_reset();
            m_fft_items.delay_display_vec.push_back(std::move(displayDelay));
            ps_ptr<uint8_t> peakDelay;
            peakDelay.calloc(FFT_DELAY, nullptr, false);
            peakDelay.fifo_reset();
            m_fft_items.delay_peak_vec.push_back(std::move(peakDelay));
        }

        //--------------------------------------------------------------------------
        // FFT initialization
        //--------------------------------------------------------------------------
        esp_err_t err = dsps_fft2r_init_fc32(nullptr, m_fft_items.FFT_SIZE);
        if (err != ESP_OK) { AUDIO_LOG_ERROR("err {}", err); }
    }

    // dynamics
    uint8_t bars_attack_step = settings.SP_BARS_ATTACK_STEP;   // bars rising steps
    uint8_t bars_release_step = settings.SP_BARS_RELEASE_STEP; // bars falling steps
    uint8_t peak_attack_step = settings.SP_PEAK_ATTACK_STEP;   // peak rising steps
    uint8_t peak_release_step = settings.SP_PEAK_RELEASE_STEP; // peak falling steps
    uint8_t bars_hold_cycles = settings.SP_BARS_HOLD_CYCLES;   // bars hold_cycles * x ms
    uint8_t peak_hold_cycles = settings.SP_PEAK_HOLD_CYCLES;   // peak hold_cycles * x ms

    if (m_decoder) {
        for (int i = 0; i < len / 2; i++) { // always stereo
            int16_t s = ((buff[i * 2] >> 17) + (buff[i * 2 + 1] >> 17));
            m_fft_items.samples_buffer[m_fft_items.samples_buffer_index++] = s;
            if (m_fft_items.samples_buffer_index == m_fft_items.FFT_SIZE) {
                //----------------------------------------------------------------------------------
                // FFT
                //----------------------------------------------------------------------------------
                for (uint16_t i = 0; i < m_fft_items.FFT_SIZE; i++) {
                    m_fft_items.fft_in[2 * i] = (float)m_fft_items.samples_buffer[i] * m_fft_items.window[i]; // Real part
                    m_fft_items.fft_in[2 * i + 1] = 0.0f;                                                     // Imaginary part
                }
                dsps_fft2r_fc32(m_fft_items.fft_in.get(), m_fft_items.FFT_SIZE);
                // Bit-Reversal
                dsps_bit_rev_fc32(m_fft_items.fft_in.get(), m_fft_items.FFT_SIZE);
                // Convert the output to standard frequency format
                dsps_cplx2reC_fc32(m_fft_items.fft_in.get(), m_fft_items.FFT_SIZE);
                //----------------------------------------------------------------------------------
                memmove(m_fft_items.samples_buffer.get(), m_fft_items.samples_buffer.get() + (m_fft_items.FFT_SIZE / 2), (m_fft_items.FFT_SIZE / 2) * sizeof(int16_t));
                m_fft_items.samples_buffer_index = m_fft_items.FFT_SIZE / 2;

                m_fft_items.count += m_fft_items.FFT_SIZE / 2;
                if (m_fft_items.count >= m_fft_items.samps_x_ms) {
                    m_fft_items.count -= m_fft_items.samps_x_ms;

                    for (int b = 0; b < m_fft_items.NUM_BANDS; b++) {
                        float power = 0.0f;

                        for (int i = fftBands[b].firstBin; i <= fftBands[b].lastBin; i++) {
                            float re = m_fft_items.fft_in[2 * i];
                            float im = m_fft_items.fft_in[2 * i + 1];
                            power += re * re + im * im;
                        }

                        power *= fftBands[b].invCount;
                        float db = 10.0f * log10f(power + 1.0f);
                        db = std::clamp(db, DB_MIN, DB_MAX);
                        float x = (db - DB_MIN) / (DB_MAX - DB_MIN);
                        m_fft_items.measured_vec[b] = uint8_t(x * 255.0f + 0.5f);

                        newVal(&m_fft_items.display_vec[b], m_fft_items.measured_vec[b], bars_attack_step, bars_release_step, bars_hold_cycles, &m_fft_items.bars_hold_vec[b]);
                        newVal(&m_fft_items.peak_vec[b], m_fft_items.measured_vec[b], peak_attack_step, peak_release_step, peak_hold_cycles, &m_fft_items.peak_hold_vec[b]);

                        m_fft_items.delayed_display_vec[b] = m_fft_items.delay_display_vec[b].fifo(m_fft_items.display_vec[b]);
                        m_fft_items.delayed_peak_vec[b] = m_fft_items.delay_peak_vec[b].fifo(m_fft_items.peak_vec[b]);
                    }
                    info(*this, Audio::evt_spectrum, m_fft_items.delayed_display_vec, m_fft_items.delayed_peak_vec);
                }
            }
            m_fft_items.is_down = false;
        }
    } else { // !m_decoder

        if (m_fft_items.delayed_display_vec.size() != m_fft_items.NUM_BANDS) return; // init first
        if (m_fft_items.is_down) return;

        for (int b = 0; b < m_fft_items.NUM_BANDS; b++) {
            newVal(&m_fft_items.display_vec[b], 0, bars_attack_step, bars_release_step, bars_hold_cycles, &m_fft_items.bars_hold_vec[b]);
            newVal(&m_fft_items.peak_vec[b], 0, peak_attack_step, peak_release_step, peak_hold_cycles, &m_fft_items.peak_hold_vec[b]);
            m_fft_items.delayed_display_vec[b] = m_fft_items.delay_display_vec[b].fifo(m_fft_items.display_vec[b]);
            m_fft_items.delayed_peak_vec[b] = m_fft_items.delay_peak_vec[b].fifo(m_fft_items.peak_vec[b]);
        }
        info(*this, Audio::evt_spectrum, m_fft_items.delayed_display_vec, m_fft_items.delayed_peak_vec);

        uint16_t sum = 0;
        for (int b = 0; b < m_fft_items.NUM_BANDS; b++) {
            sum += m_fft_items.delayed_display_vec[b];
            sum += m_fft_items.delayed_peak_vec[b];
        }
        if (sum == 0) m_fft_items.is_down = true;
    }
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::Gain(int32_t* buff, size_t len) {
    /* important: these multiplications must all be signed ints, or the result will be invalid */
    int32_t* s32;
    for (int i = 0; i < len / 2; i++) {
        s32 = buff + (i * 2);
        s32[LEFTCHANNEL] *= m_audio_items.limiter[LEFTCHANNEL];
        s32[RIGHTCHANNEL] *= m_audio_items.limiter[RIGHTCHANNEL];
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::antiAutoMute(int32_t* buff, size_t len) {
    bool allZero = true;
    for (size_t i = 0; i < len; i++) {
        if ((buff[i * 2] != 0) && (buff[i * 2 + 1] != 0)) {
            allZero = false;
            break;
        }
    }
    if (allZero) {
        AUDIO_LOG_DEBUG("all zero");
        for (size_t i = 0; i < len; i += 2) {
            int32_t v = ((i >> 1) & 1) ? 256 : -256;
            buff[i] = v;
            buff[i + 1] = v;
        }
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::inBufferFilled() {
    // current audio input buffer fillsize in bytes
    return InBuff.bufferFilled();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::inBufferFree() {
    // current audio input buffer free space in bytes
    return InBuff.freeSpace();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getInBufferSize() {
    // current audio input buffer size in bytes
    return InBuff.getBufsize();
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::stereo2mono(int32_t* buff, size_t len) {

    for (size_t i = 0; i + 1 < len; i += 2) {
        int64_t l = buff[i];
        int64_t r = buff[i + 1];
        int32_t m = (int32_t)((l + r) >> 1); // average, without overflow
        buff[i] = m;                         // Left
        buff[i + 1] = m;                     // Right
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
//            ***     D i g i t a l   b i q u a d r a t i c     f i l t e r     ***
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::IIR_calculateCoefficients() { // Infinite Impulse Response (IIR) filters

    AUDIO_LOG_DEBUG("gain gain_ls_db {}, gain gain_peq_db {}, gain gain_hs_db {}", m_audio_items.gain_ls_db, m_audio_items.gain_peq_db, m_audio_items.gain_hs_db);

    const float FcLS = settings.FREQ_LS_HZ;     // Frequency LowShelf(Hz)
    const float FcPKEQ = settings.FREQ_PEAK_HZ; // Frequency PeakEQ(Hz)
    const float FcHS = settings.FREQ_HS_HZ;     // Frequency HighShelf(Hz)
    const float QS = settings.QUALITY_SLOPE;    // Quality Slope (Shelf)

    float normFreqLS = FcLS / m_i2s_items.sampleRate;    // filter cut off frequency
    float normFreqPEQ = FcPKEQ / m_i2s_items.sampleRate; // filter center frequency
    float normFreqHS = FcHS / m_i2s_items.sampleRate;    // filter cut off frequency

    float total_boost_db = fmax(fmax(fmax(0, m_audio_items.gain_ls_db), m_audio_items.gain_peq_db), m_audio_items.gain_hs_db); // dynamic headroom
    m_audio_items.pre_gain = powf(10.0, -total_boost_db / 20);

    auto dsps_biquad_gen_peakingEQ_f32 = [&](float* c, float f, float g, const float Q) -> void {
        float A = powf(10.0f, g / 40.0f);
        float w0 = 2.0f * M_PI * f;
        float cw = cosf(w0);
        float sw = sinf(w0);
        float alpha = sw / (2.0f * Q);
        float b0 = 1.0f + alpha * A;
        float b1 = -2.0f * cw;
        float b2 = 1.0f - alpha * A;
        float a0 = 1.0f + alpha / A;
        float a1 = -2.0f * cw;
        float a2 = 1.0f - alpha / A;
        c[0] = b0 / a0;
        c[1] = b1 / a0;
        c[2] = b2 / a0;
        c[3] = a1 / a0;
        c[4] = a2 / a0;
    };

    dsps_biquad_gen_lowShelf_f32(m_audio_items.coeffs[LOWSHELF], normFreqLS, m_audio_items.gain_ls_db, QS);
    dsps_biquad_gen_peakingEQ_f32(m_audio_items.coeffs[PEAKINGEQ], normFreqPEQ, m_audio_items.gain_peq_db, QS); // my own calc.
    dsps_biquad_gen_highShelf_f32(m_audio_items.coeffs[HIFGSHELF], normFreqHS, m_audio_items.gain_hs_db, QS);

    AUDIO_LOG_DEBUG("\n([{}, {}, {}], [1.0, {}, {}]), # LOWSHELF\n([{},  {},  {} ], [1.0, {},  {} ]), # PEAKINGEQ\n([{}, {}, {}], [1.0, {}, {}]), # HIGHSHELF\n", m_audio_items.coeffs[0][0],
                    m_audio_items.coeffs[0][1], m_audio_items.coeffs[0][2], m_audio_items.coeffs[0][3], m_audio_items.coeffs[0][4], m_audio_items.coeffs[1][0], m_audio_items.coeffs[1][1],
                    m_audio_items.coeffs[1][2], m_audio_items.coeffs[1][3], m_audio_items.coeffs[1][4], m_audio_items.coeffs[2][0], m_audio_items.coeffs[2][1], m_audio_items.coeffs[2][2],
                    m_audio_items.coeffs[2][3], m_audio_items.coeffs[2][4]);
    AUDIO_LOG_DEBUG("m_audio_items.pre_gain {}", m_audio_items.pre_gain);
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::IIR_filter(int32_t* buff, size_t len) {
    int32_t* s32;
    float    s[2];
    for (int i = 0; i < len / 2; i++) {
        s32 = buff + (i * 2);
        s[LEFTCHANNEL] = (float)(s32[LEFTCHANNEL] * m_audio_items.pre_gain);
        s[RIGHTCHANNEL] = (float)(s32[RIGHTCHANNEL] * m_audio_items.pre_gain);
        dsps_biquad_sf32(s, s, 1, m_audio_items.coeffs[0], m_audio_items.state_biquad[0]);
        dsps_biquad_sf32(s, s, 1, m_audio_items.coeffs[1], m_audio_items.state_biquad[1]);
        dsps_biquad_sf32(s, s, 1, m_audio_items.coeffs[2], m_audio_items.state_biquad[2]);
        s32[LEFTCHANNEL] = (int32_t)std::clamp(s[LEFTCHANNEL], -2147483648.0f, 2147483647.0f);
        s32[RIGHTCHANNEL] = (int32_t)std::clamp(s[RIGHTCHANNEL], -2147483648.0f, 2147483647.0f);
    }
    return;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
//    AAC - T R A N S P O R T S T R E A M
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
bool Audio::ts_parsePacket(uint8_t* packet, uint8_t* packetStart, uint8_t* packetLength) {

    bool log = false;

    const uint8_t TS_PACKET_SIZE = 188;
    const uint8_t PAYLOAD_SIZE = 184;
    const uint8_t PID_ARRAY_LEN = 4;

    (void)PAYLOAD_SIZE; // suppress [-Wunused-variable]

    if (packet == NULL) {
        if (log) AUDIO_LOG_WARN("parseTS reset");
        m_tspp.reset();
        return true;
    }

    // --------------------------------------------------------------------------------------------------------
    // 0. Byte SyncByte  | 0 | 1 | 0 | 0 | 0 | 1 | 1 | 1 | always bit pattern of 0x47
    //---------------------------------------------------------------------------------------------------------
    // 1. Byte           |PUSI|TP|   |PID|PID|PID|PID|PID|
    //---------------------------------------------------------------------------------------------------------
    // 2. Byte           |PID|PID|PID|PID|PID|PID|PID|PID|
    //---------------------------------------------------------------------------------------------------------
    // 3. Byte           |TSC|TSC|AFC|AFC|CC |CC |CC |CC |
    //---------------------------------------------------------------------------------------------------------
    // 4.-187. Byte      |Payload data if AFC==01 or 11  |
    //---------------------------------------------------------------------------------------------------------

    // PUSI Payload unit start indicator, set when this packet contains the first byte of a new payload unit.
    //      The first byte of the payload will indicate where this new payload unit starts.
    // TP   Transport priority, set when the current packet has a higher priority than other packets with the same PID.
    // PID  Packet Identifier, describing the payload data.
    // TSC  Transport scrambling control, '00' = Not scrambled.
    // AFC  Adaptation field control, 01 – no adaptation field, payload only, 10 – adaptation field only, no payload,
    //                                11 – adaptation field followed by payload, 00 – RESERVED for future use
    // CC   Continuity counter, Sequence number of payload packets (0x00 to 0x0F) within each stream (except PID 8191)

    // for(int i = 1; i < 188; i++) {printf("%02X ", packet[i - 1]); if(i && (i % 16 == 0)) printf("\n");}
    // printf("\n----------\n");

    if (packet[0] != 0x47) {
        AUDIO_LOG_ERROR("ts SyncByte not found, first bytes are 0x{:02X} 0x{:02X} 0x{:02X} 0x{:02X}", packet[0], packet[1], packet[2], packet[3]);
        stopSong();
        return false;
    }
    int PID = (packet[1] & 0x1F) << 8 | (packet[2] & 0xFF);
    if (log) AUDIO_LOG_INFO("PID: 0x{:04X} ({})", PID, PID);
    int PUSI = (packet[1] & 0x40) >> 6;
    if (log) AUDIO_LOG_INFO("Payload Unit Start Indicator: {}", PUSI);
    int AFC = (packet[3] & 0x30) >> 4;
    if (log) AUDIO_LOG_INFO("Adaption Field Control: {}", AFC);

    int AFL = -1;
    if ((AFC & 0b10) == 0b10) { // AFC '11' Adaptation Field followed
        AFL = packet[4] & 0xFF; // Adaptation Field Length
        if (log) AUDIO_LOG_INFO("Adaptation Field Length: {}", AFL);
    }
    int PLS = PUSI ? 5 : 4;      // PayLoadStart, Payload Unit Start Indicator
    if (AFL > 0) PLS += AFL + 1; // skip adaption field

    if (AFC == 2) { // The TS package contains only an adaptation Field and no user data.
        *packetStart = AFL + 1;
        *packetLength = 0;
        return true;
    }

    if (PID == 0) {
        // Program Association Table (PAT) - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
        if (log) AUDIO_LOG_INFO("PAT");
        m_tspp.pidNumber = 0;
        m_tspp.pidOfAAC = 0;

        int startOfProgramNums = 8;
        int lengthOfPATValue = 4;
        int sectionLength = ((packet[PLS + 1] & 0x0F) << 8) | (packet[PLS + 2] & 0xFF);
        if (log) AUDIO_LOG_INFO("Section Length: {}", sectionLength);
        int program_number, program_map_PID;
        int indexOfPids = 0;
        (void)program_number; // [-Wunused-but-set-variable]
        for (int i = startOfProgramNums; i <= sectionLength; i += lengthOfPATValue) {
            program_number = ((packet[PLS + i] & 0xFF) << 8) | (packet[PLS + i + 1] & 0xFF);
            program_map_PID = ((packet[PLS + i + 2] & 0x1F) << 8) | (packet[PLS + i + 3] & 0xFF);
            if (log) AUDIO_LOG_INFO("Program Num: 0x{:04X}({}) PMT PID: 0x{:04X}({})", program_number, program_number, program_map_PID, program_map_PID);
            m_tspp.pids[indexOfPids++] = program_map_PID;
        }
        m_tspp.pidNumber = indexOfPids;
        *packetStart = 0;
        *packetLength = 0;
        return true;
    } else if (PID == m_tspp.pidOfAAC) {
        if (log) AUDIO_LOG_INFO("AAC");
        uint8_t posOfPacketStart = 4;
        if (AFL >= 0) {
            posOfPacketStart = 5 + AFL;
            if (log) AUDIO_LOG_INFO("posOfPacketStart: {}", posOfPacketStart);
        }
        // Packetized Elementary Stream (PES) - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
        if (log) AUDIO_LOG_INFO("PES_DataLength {}", m_tspp.PES_DataLength);
        if (m_tspp.PES_DataLength > 0) {
            *packetStart = posOfPacketStart + m_tspp.fillData;
            *packetLength = TS_PACKET_SIZE - posOfPacketStart - m_tspp.fillData;
            if (log) AUDIO_LOG_INFO("packetlength {}", *packetLength);
            m_tspp.fillData = 0;
            m_tspp.PES_DataLength -= (*packetLength);
            return true;
        } else {
            int firstByte = packet[posOfPacketStart] & 0xFF;
            int secondByte = packet[posOfPacketStart + 1] & 0xFF;
            int thirdByte = packet[posOfPacketStart + 2] & 0xFF;
            if (log) AUDIO_LOG_INFO("First 3 bytes: 0x{:02X}, 0x{:02X}, 0x{:02X}", firstByte, secondByte, thirdByte);
            if (firstByte == 0x00 && secondByte == 0x00 && thirdByte == 0x01) { // Packet start code prefix
                // --------------------------------------------------------------------------------------------------------
                // posOfPacketStart + 0...2     0x00, 0x00, 0x01                                          PES-Startcode
                //---------------------------------------------------------------------------------------------------------
                // posOfPacketStart + 3         0xE0 (Video) od 0xC0 (Audio)                              StreamID
                //---------------------------------------------------------------------------------------------------------
                // posOfPacketStart + 4...5     0xLL, 0xLL                                                PES Packet length
                //---------------------------------------------------------------------------------------------------------
                // posOfPacketStart + 6...7                                                               PTS/DTS Flags
                //---------------------------------------------------------------------------------------------------------
                // posOfPacketStart + 8         0xXX                                                      header length
                //---------------------------------------------------------------------------------------------------------

                uint8_t StreamID = packet[posOfPacketStart + 3] & 0xFF;
                if (StreamID >= 0xC0 && StreamID <= 0xDF) { ; } // okay ist audio stream
                if (StreamID >= 0xE0 && StreamID <= 0xEF) {
                    AUDIO_LOG_ERROR("video stream!");
                    return false;
                }
                int PES_PacketLength = ((packet[posOfPacketStart + 4] & 0xFF) << 8) + (packet[posOfPacketStart + 5] & 0xFF);
                if (log) AUDIO_LOG_INFO("PES PacketLength: {}", PES_PacketLength);
                bool PTS_flag = false;
                bool DTS_flag = false;
                int  flag_byte1 = packet[posOfPacketStart + 6] & 0xFF;
                int  flag_byte2 = packet[posOfPacketStart + 7] & 0xFF;
                (void)flag_byte2; // unused yet
                if (flag_byte1 & 0b10000000) PTS_flag = true;
                if (flag_byte1 & 0b00000100) DTS_flag = true;
                if (log && PTS_flag) AUDIO_LOG_INFO("PTS_flag is set");
                if (log && DTS_flag) AUDIO_LOG_INFO("DTS_flag is set");
                uint8_t PES_HeaderDataLength = packet[posOfPacketStart + 8] & 0xFF;
                if (log) AUDIO_LOG_INFO("PES_headerDataLength {}", PES_HeaderDataLength);

                m_tspp.PES_DataLength = PES_PacketLength;
                int startOfData = PES_HeaderDataLength + 9;
                if (posOfPacketStart + startOfData >= 188) { // only fillers in packet
                    if (log) AUDIO_LOG_INFO("posOfPacketStart + startOfData {}", posOfPacketStart + startOfData);
                    *packetStart = 0;
                    *packetLength = 0;
                    m_tspp.PES_DataLength -= (PES_HeaderDataLength + 3);
                    m_tspp.fillData = (posOfPacketStart + startOfData) - 188;
                    if (log) AUDIO_LOG_INFO("fillData {}", m_tspp.fillData);
                    return true;
                }
                if (log) AUDIO_LOG_INFO("First AAC data byte: {:02X}", packet[posOfPacketStart + startOfData]);
                if (log) AUDIO_LOG_INFO("Second AAC data byte: {:02X}", packet[posOfPacketStart + startOfData + 1]);
                *packetStart = posOfPacketStart + startOfData;
                *packetLength = TS_PACKET_SIZE - posOfPacketStart - startOfData;
                m_tspp.PES_DataLength -= (*packetLength);
                m_tspp.PES_DataLength -= (PES_HeaderDataLength + 3);
                return true;
            }
            if (firstByte == 0 && secondByte == 0 && thirdByte == 0) {
                // PES packet startcode prefix is 0x000000
                // skip such packets
                return true;
            }
        }
        if (posOfPacketStart == TS_PACKET_SIZE) {
            *packetStart = 0;
            *packetLength = 188;
            return true; // dummy packet (maybe contains "lorem ipsum ...")
        }

        *packetStart = 0;
        *packetLength = 0;
        AUDIO_LOG_ERROR("PES not found");
        return true;
    } else if (m_tspp.pidNumber) {
        //  Program Map Table (PMT) - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
        for (int i = 0; i < m_tspp.pidNumber; i++) {
            if (PID == m_tspp.pids[i]) {
                if (log) AUDIO_LOG_DEBUG("PMT");
                int staticLengthOfPMT = 12;
                int sectionLength = ((packet[PLS + 1] & 0x0F) << 8) | (packet[PLS + 2] & 0xFF);
                if (log) AUDIO_LOG_DEBUG("Section Length: {}", sectionLength);
                int programInfoLength = ((packet[PLS + 10] & 0x0F) << 8) | (packet[PLS + 11] & 0xFF);
                if (log) AUDIO_LOG_DEBUG("Program Info Length: {}", programInfoLength);
                int cursor = staticLengthOfPMT + programInfoLength;
                while (cursor < sectionLength - 1) {
                    int streamType = packet[PLS + cursor] & 0xFF;
                    int elementaryPID = ((packet[PLS + cursor + 1] & 0x1F) << 8) | (packet[PLS + cursor + 2] & 0xFF);
                    if (log) AUDIO_LOG_DEBUG("Stream Type: 0x{:02X} Elementary PID: 0x{:04X}", streamType, elementaryPID);

                    if (streamType == 0x0F || streamType == 0x11 || streamType == 0x04) {
                        if (log) AUDIO_LOG_DEBUG("AAC PID discover");
                        m_tspp.pidOfAAC = elementaryPID;
                    }
                    int esInfoLength = ((packet[PLS + cursor + 3] & 0x0F) << 8) | (packet[PLS + cursor + 4] & 0xFF);
                    if (log) AUDIO_LOG_DEBUG("ES Info Length: 0x{:04X}", esInfoLength);
                    cursor += 5 + esInfoLength;
                }
            }
        }
        *packetStart = 0;
        *packetLength = 0;
        return true;
    }
    // PES received before PAT and PMT seen
    *packetStart = 0;
    *packetLength = 0;
    if (PID > 0) { return true; }
    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
//    W E B S T R E A M  -  H E L P   F U N C T I O N S
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
bool Audio::readMetadata(uint32_t maxBytes, uint16_t* readedBytes, bool first) {
    *readedBytes = 0;
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (first) {
        m_rmet.pos_ml = 0; // determines the current position in metaline
        m_rmet.metaDataSize = 0;
        m_rmet.res = 0;
        m_metadataBuff.clear();
        return true;
    }
    // - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
    if (!maxBytes) return false; // guard
    if (!m_rmet.metaDataSize) {
        int b = audioFileRead(); // First byte of metadata?

        if (b < 0) {
            AUDIO_LOG_WARN("client->read() failed ({})", b);
            return false;
        }

        AUDIO_LOG_DEBUG("ICY length byte: 0x{:02X}, value={}, metacount={}, chunkSize={}", b, b, m_metacount, m_pwst.chunkSize);

        m_rmet.metaDataSize = b * 16; // New count for metadata including length byte, max 4096
        m_rmet.pos_ml = 0;
        m_metadataBuff[m_rmet.pos_ml] = 0; // Prepare for new line
        *readedBytes = 1;
        maxBytes -= 1;
    }
    if (!m_rmet.metaDataSize) { return *readedBytes; } // metalen is 0

    int32_t a = audioFileRead((uint8_t*)&m_metadataBuff[m_rmet.pos_ml], std::min(m_rmet.metaDataSize - m_rmet.pos_ml, maxBytes));
    if (a > 0) {
        m_rmet.res += a;
        *readedBytes += a;
        m_rmet.pos_ml += a;
    }
    if (m_rmet.pos_ml == m_rmet.metaDataSize) {
        m_metadataBuff[m_rmet.pos_ml] = '\0';
        // m_metadataBuff.hex_dump(m_rmet.metaDataSize);
        if (m_metadataBuff.strlen() > 0) { // Any info present?
            // metaline contains artist and song name.  For example:
            // "StreamTitle='Don McLean - American Pie';StreamUrl='';"
            // Sometimes it is just other info like:
            // "StreamTitle='60s 03 05 Magic60s';StreamUrl='';"
            // Isolate the StreamTitle, remove leading and trailing quotes if present.
            latinToUTF8(m_metadataBuff);                             // convert to UTF-8 if necessary
            int pos = m_metadataBuff.index_of_icase("song_spot", 0); // remove some irrelevant infos
            if (pos > 3) {                                           // e.g. song_spot="T" MediaBaseId="0" itunesTrackId="0"
                m_metadataBuff[pos] = 0;
            }
            showstreamtitle(m_metadataBuff.get()); // Show artist and title if present in metadata
        }
        m_rmet.metaDataSize = 0;
        m_rmet.pos_ml = 0;
        m_metadataBuff[m_rmet.pos_ml] = 0; // Prepare for new line
    } else {
        return false; // not enough data, next round
    }
    m_metadataBuff.clear();
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::getChunkSize(uint16_t* readedBytes, bool first) {

    // <chunk-size in hex>\r\n
    // <chunk-data\r\n
    // <chunk-size in hex>\r\n
    // <chunk-data\r\n
    // ...
    // 0\r\n
    // \r\n

    constexpr uint16_t CHUNK_LINE_LENGTH = 255;

    ps_ptr<char> hex_str;
    int16_t      idx1, idx2, idx3;
    int32_t      chunkSize = -1;

    if (first) {
        m_gchs.reset();
        return 0;
    }
    if (!m_gchs.chunkLine.valid()) m_gchs.chunkLine.calloc(CHUNK_LINE_LENGTH, "m_gchs1.chunkLine");

    auto hex_to_int = [&](ps_ptr<char> hexstr) -> int32_t {
        if (!hexstr.valid()) return -1;
        for (int i = 0; i < hexstr.strlen(); i++) {
            if (!isxdigit(hexstr[i])) return -1;
        }
        return hexstr.to_int32(16);
    };

    *readedBytes = 0;

    while (true) {
        int16_t b = audioFileRead();
        if (b == -1) { // need mor data
            chunkSize = -1;
            break;
        }

        m_gchs.chunkLine[m_gchs.position] = b;
        *readedBytes += 1;
        m_gchs.position += 1;

        if (m_gchs.chunkLine == "\r\n") { // skip CRLF
            m_gchs.chunkLine.clear();
            m_gchs.position = 0;
            AUDIO_LOG_DEBUG("skip CRLF");
        }

        if (m_gchs.position == CHUNK_LINE_LENGTH) {
            AUDIO_LOG_ERROR("ChunkLine is too long");
            m_gchs.chunkLine.hex_dump(CHUNK_LINE_LENGTH);
            goto error;
        }
        if (m_gchs.chunkLine.ends_with("\r\n") && m_gchs.chunkSize == -1) {
            idx1 = m_gchs.chunkLine.index_of(";");
            if (idx1 > 0) {                                                 // extension follows, e.g. "AF4;test=123\r\n"
                hex_str = m_gchs.chunkLine.substr(0, idx1);                 // "AF4;test=123\r\n" -> "AF4"
                ps_ptr<char> extension = m_gchs.chunkLine.substr(idx1 + 1); // "AF4;test=123\r\n" -> "test=123\r\n"
                extension = extension.substr(0, extension.strlen() - 2);    // "test=123\r\n" -> "test=123"
                if (extension != m_gchs.extension) {
                    m_gchs.extension = extension;
                    AUDIO_LOG_INFO("extension {}", m_gchs.extension);
                }
            } else {
                hex_str = m_gchs.chunkLine.substr(0, m_gchs.chunkLine.strlen() - 2); // "AF4\r\n" -> "AF4"
            }
            m_gchs.chunkSize = hex_to_int(hex_str); // "AF4" -> 2804
            if (m_gchs.chunkSize == -1) {
                AUDIO_LOG_ERROR("Invalid char in hex_str");
                hex_str.hex_dump(20);
                goto error;
            }
        }
        if (m_gchs.chunkSize > 0) {
            chunkSize = m_gchs.chunkSize;
            break;
        } else { // m_gchs1.chunkSize is 0
            if (m_gchs.chunkLine.ends_with("\r\n\r\n")) {
                idx1 = m_gchs.chunkLine.index_of("\r\n");
                idx2 = m_gchs.chunkLine.index_of("\r\n\r");
                if (idx1 == idx2) {
                    //  e.g. "000\r\n\r\n" or "0\r\n\r\n" or "0;end=true\r\n\r\n"
                } else { // can have trailer "0\r\nContent-MD5: abcdef\r\nServer: xyz\r\n\r\n"
                    m_gchs.trailer = m_gchs.chunkLine.substr(idx1 + 1, idx1 - idx2);
                    AUDIO_LOG_INFO("trailer {}", m_gchs.trailer);
                }
                chunkSize = 0;
                break;
            }
        }
    }

    AUDIO_LOG_DEBUG("chunkSize {}", chunkSize);
    if (chunkSize == -1) {
        if (millis() - m_gchs.timeStamp > 3000) {
            AUDIO_LOG_WARN("timeout while get next chunkSize");
            m_gchs.timeStamp = millis();
        }
    }
    if (chunkSize >= 0) {
        m_gchs.chunkSize = -1;
        m_gchs.position = 0;
        m_gchs.chunkLine.clear();
        m_gchs.timeStamp = millis();
    }
    return chunkSize;

error:
    m_gchs.reset();
    return -100;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
bool Audio::readID3V1Tag() {
    if (m_codec != CODEC_MP3) return false;
    ps_ptr<char> chBuff;
    chBuff.alloc(256, "chBuff");

    const uint8_t* p = InBuff.getReadPtr();

    // Lambda for simplification
    auto readID3Field = [&](ps_ptr<char>& field, const uint8_t* src, size_t len, const char* label = nullptr) {
        field.alloc(len + 1, "field");
        memcpy(field.get(), src, len);
        field[len] = '\0';
        latinToUTF8(field);
        if (field.strlen() > 0 && label) {
            field.insert(label, 0);
            info(*this, Audio::evt_id3data, "{}", field.get());
        }
    };

    if (InBuff.bufferFilled() == 128 && startsWith((const char*)p, "TAG")) {
        ps_ptr<char> title, artist, album, year, comment;

        readID3Field(title, p + 3, 30, "Title: ");
        readID3Field(artist, p + 33, 30, "Artist: ");
        readID3Field(album, p + 63, 30, "Album: ");
        readID3Field(year, p + 93, 4, "Year: ");
        readID3Field(comment, p + 97, 30, "Comment: ");

        uint8_t zeroByte = p[125];
        uint8_t track = p[126];
        uint8_t genre8 = p[127];

        info(*this, Audio::evt_info, zeroByte ? "ID3 version: 1" : "ID3 Version 1.1");

        if (zeroByte == 0) {
            sprintf(chBuff.get(), "Track Number: %d", track);
            info(*this, Audio::evt_id3data, "{}", chBuff.get());
        }

        if (genre8 < 192) {
            sprintf(chBuff.get(), "Genre: %d", genre8);
            info(*this, Audio::evt_id3data, "{}", chBuff.get());
        }

        return true;
    }

    if (InBuff.bufferFilled() == 227 && startsWith((const char*)p, "TAG+")) { // "TAG+" "can exist as an extension, does not overwrite" TAG"
        info(*this, Audio::evt_info, "ID3 version: 1 - Enhanced TAG");

        ps_ptr<char> title, artist, album, genre;

        readID3Field(title, p + 4, 60, "Title: ");
        readID3Field(artist, p + 64, 60, "Artist: ");
        readID3Field(album, p + 124, 60, "Album: ");
        readID3Field(genre, p + 185, 30, "Genre: ");

        // optional expansion: speed, start-time, end-time
        return true;
    }

    return false;
    // [1] https://en.wikipedia.org/wiki/List_of_ID3v1_Genres
    // [2] https://en.wikipedia.org/wiki/ID3#ID3v1_and_ID3v1.1[5]
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::newInBuffStart(int32_t resumeFilePos) {
    int32_t  offset;
    int32_t  bw;
    uint32_t buffFillValue;

    if (m_controlCounter != 100) {
        AUDIO_LOG_WARN("timeOffset not possible (1)");
        return -1;
    }
    if (m_resumeFilePos >= (int32_t)m_audioDataStart + m_audioDataSize) {
        AUDIO_LOG_WARN("timeOffset not possible (2)");
        return -1;
    }
    if ((m_codec == CODEC_M4A) && !m_stsz_position) {
        AUDIO_LOG_WARN("timeOffset not possible (3)");
        return -1;
    }

    if (resumeFilePos < (int32_t)m_audioDataStart) resumeFilePos = m_audioDataStart; // keep resumeFilePos within the audio data
    buffFillValue = std::min<uint32_t>(m_audioDataStart + m_audioDataSize - resumeFilePos, UINT16_MAX);
    AUDIO_LOG_DEBUG("new InBuff start at m_resumeFilePos {}, m_audioDataStart {}, buffFillValue {}", m_resumeFilePos, m_audioDataStart, buffFillValue);
    if (buffFillValue < InBuff.getMaxBlockSize()) {
        AUDIO_LOG_WARN("timeOffset not possible (4)");
        return -1;
    }

    // --- enter critical area ------------------------------------------
    xSemaphoreTake(mutex_audioTaskIsDecoding, pdMS_TO_TICKS(1000));
    m_f_lockInBuffer = true;
    m_f_allDataReceived = false; // ------- prepare InBuff ------
    audioFileSeek(resumeFilePos);
    InBuff.reset();

    bw = audioFileRead(InBuff.getWritePtr(), buffFillValue, 3000);
    if (bw != buffFillValue) goto fail;

    InBuff.bytesWritten(bw);

    switch (m_codec) {
        case CODEC_M4A: offset = m4a_correctResumeFilePos(); break;    //
        case CODEC_WAV: offset = wav_correctResumeFilePos(); break;    // WAV have 4-Byte-Boundaries
        case CODEC_MP3: offset = mp3_correctResumeFilePos(); break;    //
        case CODEC_FLAC: offset = flac_correctResumeFilePos(); break;  //
        case CODEC_VORBIS: offset = ogg_correctResumeFilePos(); break; // next OggS
        case CODEC_OPUS: offset = ogg_correctResumeFilePos(); break;   // next OggS
        default: offset = -1; break;                                   // unknoen coec
    }
    AUDIO_LOG_DEBUG("offset {}, readSpace {}", offset, InBuff.readSpace());

    if (offset >= 0) {
        m_decoder->clear();
        InBuff.bytesWasRead(offset);
        m_audioDataReadPtr = (resumeFilePos + offset) - m_audioDataStart;
        m_f_lockInBuffer = false;
        xSemaphoreGive(mutex_audioTaskIsDecoding);
        return resumeFilePos + offset;
    }

fail:
    AUDIO_LOG_ERROR("timeOffset not possible (3)");
    xSemaphoreGive(mutex_audioTaskIsDecoding);
    stopSong();
    return -1;
}

// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
bool Audio::oggPageComplete(const uint8_t* data, size_t len) {
    // The Ogg decoders take the packets of a page straight from InBuff, so a page may be started only when all of it is there.
    // Inside a page the rest is there already: the page was complete when it was started.
    if (memcmp(data, "OggS", std::min(len, (size_t)4)) != 0) return true;
    if (len < 27) return false;
    size_t size = 27 + data[26]; // header and segment table
    if (len < size) return false;
    for (int i = 0; i < data[26]; i++) size += data[27 + i];
    return len >= size;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
bool Audio::streamDetection(uint32_t bytesAvail, bool serverClosed) {

    // a slow Ogg stream keeps only a few seconds in the buffer (see processWebStream()): low means the next page is missing
    bool low = InBuff.bufferFilled() < InBuff.getMaxBlockSize();
    if (low && m_f_ogg) low = !oggPageComplete(InBuff.getReadPtr(), InBuff.readSpace());
    if (low) {
        if (m_sdet.cnt_slow == 0) { m_sdet.tmr_slow = millis(); }
        m_sdet.cnt_slow++;
    } else {
        m_sdet.cnt_slow = 0;
        m_sdet.cnt_lost = 0;
    }

    // Low buffer for 2 seconds?
    if (m_sdet.cnt_slow && millis() - m_sdet.tmr_slow > 2000) {

        m_sdet.tmr_slow = millis();

        info(*this, Audio::evt_info, "slow stream");

        m_sdet.cnt_slow = 0;
        m_sdet.cnt_lost++;
    }

    // If bytes are still arriving the stream is NOT lost.
    if (bytesAvail) { m_sdet.cnt_lost = 0; }

    // buffer sufficiently full
    if (InBuff.bufferFilled() > InBuff.getMaxBlockSize() * 2) { return true; }

    // Só depois de vários períodos realmente sem áudio
    // consideramos o stream perdido.
    // or the server has closed the connection: no reason to wait, the buffer has been played by now
    if (m_sdet.cnt_lost >= 5 || serverClosed) {

        info(*this, Audio::evt_info, "Stream lost -> reconnect");

        connecttohost(m_lastHost.get());

        m_sdet.cnt_slow = 0;
        m_sdet.cnt_lost = 0;

        return false;
    }

    return false;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
uint32_t Audio::m4a_correctResumeFilePos() {
    // In order to jump within an m4a file, the exact beginning of an aac block must be found. Since m4a cannot be
    // streamed, i.e. there is no syncword, an imprecise jump can lead to a crash.

    if (!m_stsz_position) return m_audioDataStart; // guard

    typedef union {
        uint8_t  u8[4];
        uint32_t u32;
    } tu;
    tu uu = {};

    uint32_t i = 0, pos = m_audioDataStart;
    uint32_t filePtr = m_audioFilePosition;
    bool     found = false;
    audioFileSeek(m_stsz_position, m_stsz_numEntries * 4);

    auto read_next = [&]() -> int {
        int r = 0;
        int cnt = 0;
        while (true) {
            r = audioFileRead();
            if (r >= 0) break;
            vTaskDelay(10 / portTICK_PERIOD_MS);
            cnt++;
            if (cnt > 300) {
                AUDIO_LOG_ERROR("timeout");
                break;
            }
        }
        return r;
    };

    while (i < m_stsz_numEntries) {
        i++;
        uu.u8[3] = read_next();
        uu.u8[2] = read_next();
        uu.u8[1] = read_next();
        uu.u8[0] = read_next();

        pos += uu.u32;
        if (pos >= m_resumeFilePos) {
            found = true;
            break;
        }
    }
    if (!found) return -1; // not found

    audioFileSeek(filePtr);       // restore file pointer
    return pos - m_resumeFilePos; // return the number of bytes to jump
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::ogg_correctResumeFilePos() {
    // The starting point is the next OggS magic word
    if (InBuff.bufferFilled() < UINT16_MAX) return -1;
    vTaskDelay(1 / portTICK_PERIOD_MS);
    // // AUDIO_LOG_INFO("in_resumeFilePos {}", resumeFilePos);

    auto find_sync_word = [&](uint8_t* pos, uint32_t av) -> int {
        int steps = 0;
        while (av--) {
            if (pos[steps] == 'O') {
                if (pos[steps + 1] == 'g') {
                    if (pos[steps + 2] == 'g') {
                        if (pos[steps + 3] == 'S') { // Check for the second part of magic word
                            return steps;            // Magic word found, return the number of steps
                        }
                    }
                }
            }
            steps++;
        }
        return -1; // Return -1 if OggS magic word is not found
    };

    uint8_t* readPtr = InBuff.getReadPtr();
    size_t   av = InBuff.readSpace();
    int32_t  steps = 0;

    if (av < InBuff.getMaxBlockSize()) return -1; // guard

    steps = find_sync_word(readPtr, av);
    if (steps == -1) return -1;
    return steps; // Return the number of steps to the sync word
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::flac_correctResumeFilePos() {
    uint8_t* p = InBuff.getReadPtr();
    size_t   av = InBuff.readSpace();

    if (av < 32) return -1; // sicher gehen

    auto utf8_length = [&](uint8_t first) -> int {
        if ((first & 0x80) == 0x00) return 1; // 0xxxxxxx
        if ((first & 0xE0) == 0xC0) return 2; // 110xxxxx
        if ((first & 0xF0) == 0xE0) return 3; // 1110xxxx
        if ((first & 0xF8) == 0xF0) return 4; // 11110xxx
        if ((first & 0xFC) == 0xF8) return 5; // 111110xx
        if ((first & 0xFE) == 0xFC) return 6; // 1111110x
        if (first == 0xFE) return 7;          // 11111110
        return -1;                            // invalid UTF-8
    };

    // FLAC CRC-8
    auto crc8_update = [](uint8_t crc, uint8_t data) -> uint8_t {
        crc ^= data;
        for (int i = 0; i < 8; ++i) {
            if (crc & 0x80)
                crc = (crc << 1) ^ 0x07;
            else
                crc <<= 1;
        }
        return crc;
    };

    for (size_t i = 0; i + 14 < av; ++i) {
        // 14-Bit-Sync: 0xFFF8 oder 0xFFF9 (last 2 Bits variable!)
        uint8_t b0 = p[i + 0]; // 11111111  sync
        uint8_t b1 = p[i + 1]; // 111111rb  sync         r-reserved    b-blocking strategy
        if (b0 != 0xFF) continue;
        if ((b1 & 0xFE) != 0xF8) continue;

        uint8_t b2 = p[i + 2]; // bbbbssss   b-blocksize   s samplerate
        uint8_t blocksize_code = (b2 & 0xF0) >> 4;
        uint8_t samplerate_code = (b2 & 0x0F);

        uint8_t b3 = p[i + 3]; // ccccsssr   c-channel assignment, s sample size, r reserved
        uint8_t channel_assign = (b3 & 0xF0) >> 4;
        uint8_t bps_code = (b3 & 0x0E) >> 1; // bits per sample
        uint8_t reserved_bit = b3 & 0x01;    // has to be 0

        if (reserved_bit != 0) continue;
        if (channel_assign >= 11) continue; // 11-15 reserved
        if (bps_code == 0x07) continue;     // reserved

        size_t pos = i + 4; // first byte of UTF8
        int    len = utf8_length(p[pos]);
        if (len < 1 || pos + len >= av) continue; // invalid/incomplete header

        size_t crc_end = pos + len; // this is where the CRC byte lives

        AUDIO_LOG_DEBUG("samplerate_code {}, bps_code {} channel_assign {}, reserved_bit {}", samplerate_code, bps_code, channel_assign, reserved_bit);
        AUDIO_LOG_DEBUG("b0 {}, b1 {}, b2 {}, b3 {}", b0, b1, b2, b3);

        uint8_t crc = 0;
        for (size_t k = i; k < crc_end; ++k) crc = crc8_update(crc, p[k]);

        if (crc != p[crc_end]) continue;

        // === When we get here: 99.9999% certain it’s a real frame ===
        AUDIO_LOG_DEBUG(">>> REAL FLAC-FRAME found at offset {}", i);
        return (int32_t)i;
    }

    return -1; // No frame found in the first 64 KB
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::mp3_correctResumeFilePos() {

    int32_t  steps = 0;
    int32_t  sumSteps = 0;
    uint8_t* pos = InBuff.getReadPtr();
    size_t   av = InBuff.readSpace();

    if (av < InBuff.getMaxBlockSize()) return -1; // guard

    while (true) {
        steps = m_decoder->findSyncWord(pos, av);
        if (steps == 0) break;
        if (steps == -1) return -1;
        pos += steps;
        sumSteps += steps;
    }
    // AUDIO_LOG_INFO("found sync word at {}  sync1 = 0x{:02X}, sync2 = 0x{;02X}", readPtr - pos, *readPtr, *(readPtr + 1));
    return sumSteps; // return the position of the first byte of the frame
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
int32_t Audio::wav_correctResumeFilePos() {
    int32_t pos = m_resumeFilePos;
    uint8_t offset = 0;
    ;
    // WAV must be on 4 byte limit
    while (pos % 4 != 0) {
        offset++;
        pos++;
    }
    if (pos >= m_audioDataStart + m_audioDataSize) return 0;
    return offset;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————-
uint8_t Audio::determineCodec(uint8_t presumed_codec) {
    if (presumed_codec == CODEC_OGG) {
        // if we have contentType == application/ogg; codec cn be OPUS, FLAC or VORBIS
        // let's have a look, what it is
        uint8_t res = CODEC_NONE;
        int     idx = -1;
        idx = specialIndexOf(InBuff.getReadPtr(), "OggS", 127);
        AUDIO_LOG_DEBUG("idx {}", idx);
        if (idx == 0) {
            idx = specialIndexOf(InBuff.getReadPtr(), "OpusHead", 127);
            if (idx >= 28) { res = CODEC_OPUS; }
            idx = specialIndexOf(InBuff.getReadPtr(), "fLaC", 127);
            if (idx >= 28) { res = CODEC_FLAC; }
            idx = specialIndexOf(InBuff.getReadPtr(), "vorbis", 127);
            if (idx >= 28) { res = CODEC_VORBIS; }

            if (isFile()) { m_lastGranulePosition = getLastGranulePosition(res); } // VORBIS or OPUS only
            AUDIO_LOG_DEBUG("lastGranulePosition {}", m_lastGranulePosition);
        }
        return res;
    }

    if (m_playlistFormat == FORMAT_M3U8) return presumed_codec; // HLS or TS, nothing todo
    if (m_streamType != ST_WEBSTREAM) return presumed_codec;    // is webfile, nothing todo

    if (presumed_codec == CODEC_AAC || presumed_codec == CODEC_MP3) { // only webstream, is AAC or MP3?
        uint8_t* data = InBuff.getReadPtr();
        uint8_t  b0 = data[0];
        uint8_t  b1 = data[1];
        int8_t   mimeType = CODEC_NONE;
        if (b0 == 0xFF && (b1 & 0xF6) == 0xF0) { // AAC ADTS
            mimeType = CODEC_AAC;
        }

        else if (b0 == 0x56 && (b1 & 0xE0) == 0xE0) { // AAC LATM
            mimeType = CODEC_AAC;
        }

        else if (b0 == 0xFF && (b1 & 0xE0) == 0xE0) { // MP3
            uint8_t layer = (b1 >> 1) & 0x03;
            if (layer != 0) { // layer must not be "reserved".
                mimeType = CODEC_MP3;
            }
        }

        if (presumed_codec == mimeType) return presumed_codec;
        if (mimeType == CODEC_NONE) return presumed_codec; // is not AAC or MP3
        info(*this, Audio::evt_info, "contentType is {}, but {} found", codecname[presumed_codec], codecname[mimeType]);
        return mimeType;
    }

    return presumed_codec; // all other (native FLAC or WAV)
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
const char* Audio::getVersion() {
    trim(audioI2SVers);
    return audioI2SVers + 8;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::get_info() {

    bool any = false;
    while (true) {
        // Pull one item out of the queue while holding the lock, then release
        // the lock before invoking the callback. audio_info_callback() may call
        // back into the Audio API (e.g. connecttohost() from an Audio::evt_eof handler),
        // which in turn calls info()/enqueueInfo() and needs to lock mutex_info
        // again. Holding the lock across the callback would deadlock (mutex_info
        // is a plain std::mutex, not recursive).
        audiolib::InfoItem item;
        {
            std::lock_guard<std::mutex> lock(mutex_info);
            if (m_info_queue.queue.empty()) break;
            item = std::move(m_info_queue.queue.front());
            m_info_queue.queue.pop_front();
        }
        any = true;

        msg_t        i = {0};
        ps_ptr<char> msg = item.msg;
        i.msg = msg.c_get();
        i.e = (event_t)item.e;
        ps_ptr<char> evtstr = item.s;
        i.s = evtstr.c_get();
        i.arg1 = item.arg1;
        i.arg2 = item.arg2;
        i.i2s_num = m_i2s_items.i2s_num;
        i.vec1 = item.vec1;
        i.vec2 = item.vec2;

        audio_info_callback(i);
    }
    if (deliverMeter(evt_vu, m_meter_vu)) any = true;
    if (deliverMeter(evt_spectrum, m_meter_spectrum)) any = true;
    return any;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// Hands out the newest VU or spectrum reading, if there is one that was not handed out yet. The text is
// made here, in the task that calls loop(), not in the playback task.
bool Audio::deliverMeter(event_t e, meter_reading_t& m) {

    msg_t i = {0};
    {
        std::lock_guard<std::mutex> lock(mutex_info);
        if (!m.fresh || !audio_info_callback) return false;
        m.fresh = false;
        i.vec1 = m.vec1;
        i.vec2 = m.vec2;
    }
    const std::vector<uint32_t>& v = i.vec1;
    ps_ptr<char>                 txt;
    if (e == evt_vu && v.size() >= 4)
        txt.assignf("l: {:03}, r: {:03}, pl: {:03}, pr: {:03}", v[0], v[1], v[2], v[3]);
    else if (e == evt_spectrum && v.size() >= 15)
        txt.assignf("0...14: {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}, {:03}", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9],
                    v[10], v[11], v[12], v[13], v[14]);
    else
        txt.assign("???");
    i.msg = txt.c_get();
    i.e = e;
    i.s = eventStr[e];
    i.i2s_num = m_i2s_items.i2s_num;

    audio_info_callback(i);
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
void Audio::trim(char* str) {
    char* start = str; // keep the original pointer
    char* end;
    while (isspace((unsigned char)*start)) start++; // find the first non-space character

    if (*start == 0) { // all characters were spaces
        str[0] = '\0'; // return a empty string
        return;
    }

    end = start + strlen(start) - 1; // find the end of the string

    while (end > start && isspace((unsigned char)*end)) end--;
    end[1] = '\0'; // Null-terminate the string after the last non-space character

    // Move the trimmed string to the beginning of the memory area
    memmove(str, start, strlen(start) + 1); // +1 for '\0'
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
bool Audio::startsWith(const char* base, const char* str) {
    // fb
    char c;
    while ((c = *str++) != '\0')
        if (c != *base++) return false;
    return true;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::indexOf(const char* base, const char* str, int startIndex) {
    // fbi
    const char* p = base;
    for (; startIndex > 0; startIndex--)
        if (*p++ == '\0') return -1;
    char* pos = strstr(p, str);
    if (pos == nullptr) return -1;
    return pos - base;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::indexOf(const char* base, char ch, int startIndex) {
    // fb
    const char* p = base;
    for (; startIndex > 0; startIndex--)
        if (*p++ == '\0') return -1;
    char* pos = strchr(p, ch);
    if (pos == nullptr) return -1;
    return pos - base;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int Audio::specialIndexOf(uint8_t* base, const char* str, int baselen, bool exact) {
    int result = 0;                       // seek for str in buffer or in header up to baselen, not nullterninated
    if (strlen(str) > baselen) return -1; // if exact == true seekstr in buffer must have "\0" at the end
    for (int i = 0; i < baselen - strlen(str); i++) {
        result = i;
        for (int j = 0; j < strlen(str) + exact; j++) {
            if (*(base + i + j) != *(str + j)) {
                result = -1;
                break;
            }
        }
        if (result >= 0) break;
    }
    return result;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
int32_t Audio::min3(int32_t a, int32_t b, int32_t c) {
    uint32_t min_val = a;
    if (b < min_val) min_val = b;
    if (c < min_val) min_val = c;
    return min_val;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
//  some other functions
uint64_t Audio::bigEndian(uint8_t* base, uint8_t numBytes, uint8_t shiftLeft) {
    uint64_t result = 0; // Use uint64_t for greater caching
    if (numBytes < 1 || numBytes > 8) return 0;
    for (int i = 0; i < numBytes; i++) {
        result |= (uint64_t)(*(base + i)) << ((numBytes - i - 1) * shiftLeft); // Make sure the calculation is done correctly
    }
    if (result > SIZE_MAX) {
        AUDIO_LOG_ERROR("range overflow");
        return 0;
    }
    return result;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
ps_ptr<char> Audio::urlencode(const char* str, bool spacesOnly) {
    if (!str) { return {}; } // Enter is zero

    // Reserve memory for the result (3x the length of the input string, worst-case)
    size_t       inputLength = strlen(str);
    size_t       bufferSize = inputLength * 3 + 1; // Worst-case-Szenario
    ps_ptr<char> encoded;
    encoded.alloc(bufferSize, "encoded");
    if (!encoded.valid()) { return {}; } // memory allocation failed

    const char* p_input = str;               // Copy of the input pointer
    char*       p_encoded = encoded.get();   // pointer of the output buffer
    size_t      remainingSpace = bufferSize; // remaining space in the output buffer

    while (*p_input) {
        if (isalnum((unsigned char)*p_input)) {
            // adopt alphanumeric characters directly
            if (remainingSpace > 1) {
                *p_encoded++ = *p_input;
                remainingSpace--;
            } else {
                return {}; // security check failed
            }
        } else if (spacesOnly && *p_input != 0x20) {
            // Nur Leerzeichen nicht kodieren
            if (remainingSpace > 1) {
                *p_encoded++ = *p_input;
                remainingSpace--;
            } else {
                return {}; // security check failed
            }
        } else {
            // encode unsafe characters as '%XX'
            if (remainingSpace > 3) {
                int written = snprintf(p_encoded, remainingSpace, "%%%02X", (unsigned char)*p_input);
                if (written < 0 || written >= (int)remainingSpace) {
                    return {}; // error writing to buffer
                }
                p_encoded += written;
                remainingSpace -= written;
            } else {
                return {}; // security check failed
            }
        }
        p_input++;
    }

    // Null-terminieren
    if (remainingSpace > 0) {
        *p_encoded = '\0';
    } else {
        return {}; // security check failed
    }
    encoded.shrink_to_fit();
    return encoded;
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
// separate task for decoding and outputting the data. 'playAudioData()' is started periodically and fetches the data from the InBuffer. This ensures
// that the I2S-DMA is always sufficiently filled, even if the 'loop' is stuck.
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————

void Audio::setAudioTaskCore(uint8_t coreID) {
    if (coreID > 1) return;
    stopAudioTask();
    xSemaphoreTake(mutex_audioTask, 0.3 * configTICK_RATE_HZ);
    m_audioTaskCoreId = coreID;
    xSemaphoreGive(mutex_audioTask);
    startAudioTask();
}

void Audio::startAudioTask() {

    if (m_f_audioTaskIsRunning) {
        AUDIO_LOG_DEBUG("audio task is already running.");
        return;
    }
    AUDIO_LOG_INFO("start audio task.");
    m_f_audioTaskIsRunning = true;
    m_gain_ramp_timer = millis();

    m_audioTaskHandle = xTaskCreateStaticPinnedToCore(&Audio::audioTaskWrapper, /* Function to implement the task */
                                                      "PeriodicTask",           /* Name of the task */
                                                      AUDIO_STACK_SIZE,         /* Stack size in words */
                                                      this,                     /* Task input parameter */
                                                      2,                        /* Priority of the task */
                                                      xAudioStack,              /* Task stack */
                                                      &xAudioTaskBuffer,        /* Memory for the task's control block */
                                                      m_audioTaskCoreId         /* Core where the task should run */
    );
}

void Audio::stopAudioTask() {
    if (!m_f_audioTaskIsRunning) {
        AUDIO_LOG_DEBUG("audio task is not running.");
        return;
    }
    AUDIO_LOG_INFO("stop audio task.");
    xSemaphoreTake(mutex_audioTask, 0.3 * configTICK_RATE_HZ);
    m_f_audioTaskIsRunning = false;
    if (m_audioTaskHandle != nullptr) {
        vTaskDelete(m_audioTaskHandle);
        m_audioTaskHandle = nullptr;
    }
    xSemaphoreGive(mutex_audioTask);
}

void Audio::audioTaskWrapper(void* param) {
    Audio* audioRunner = static_cast<Audio*>(param);
    audioRunner->audioTask();
}

void Audio::audioTask() {
    while (m_f_audioTaskIsRunning) {
        vTaskDelay(1 / portTICK_PERIOD_MS); // periodically every x ms
        if (m_f_I2S_init) performAudioTask();
    }
    vTaskDelete(nullptr); // Delete this task
}

void Audio::performAudioTask() {
    int32_t dummy[2] = {0};
    if (m_decoder) {
        xSemaphoreTake(mutex_audioTask, 0.3 * configTICK_RATE_HZ);
        // one call decodes one frame; with short frames (Opus 2.5 or 5 ms) the delay of the task loop would limit the speed,
        // so decode on until a DMA buffer's worth of samples is ready, the output is full or no new samples come
        const uint32_t first = m_decodedSamples;
        for (uint8_t i = 0; i < 8; i++) {
            const uint32_t before = m_decodedSamples;
            playAudioData();
            if (m_validSamples || m_decodedSamples == before || m_decodedSamples - first >= settings.DMA_FRAME_NUM) break;
        }
        xSemaphoreGive(mutex_audioTask);
        if (millis() - m_gain_ramp_timer >= 50) {
            gain_ramp();
            m_gain_ramp_timer = millis();
        }
        return;
    } else {
        gain_ramp();
        if (SamplesBuff.bufferFilled()) {
            playChunk();
        } else {
            if (settings.VU_LEVEL) calculateVUlevel(dummy, 0);  // fade out
            if (settings.SPECTRUM) calculateSpectrum(dummy, 0); // fade out
        }
        vTaskDelay(50 / portTICK_PERIOD_MS);
        return;
    }
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
uint32_t Audio::getHighWatermark() {
    UBaseType_t highWaterMark = uxTaskGetStackHighWaterMark(m_audioTaskHandle);
    return highWaterMark; // dwords
}
// —————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————————
