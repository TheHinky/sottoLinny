#include "transcribe.h"
#include "transcribe/vad.h"
#include "json.hpp"

#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"

#include <algorithm>
#include <charconv>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/event.h>
#elif defined(__linux__)
#include <signal.h>
#include <sys/prctl.h>
#endif

namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;
constexpr int kSampleRate = 16000;
constexpr size_t maxRequestBytes = 1024 * 1024;
constexpr size_t maxVocabularyBytes = 384 * 1024;
constexpr size_t maxPromptBytes = 8192;
constexpr size_t minSamples = kSampleRate / 5;
constexpr size_t maxSamples = kSampleRate * 180;
constexpr size_t parakeetTailPadSamples = kSampleRate * 2 / 5; // 400 ms trailing silence pad.

void emit(const json &event) {
    std::cout << event.dump(-1, ' ', false, json::error_handler_t::replace) << '\n' << std::flush;
    if (!std::cout) std::_Exit(0); // The app closed its end of the pipe.
}

void emitError(const std::string &message, const std::string &id = {}) {
    json event = {{"type", "error"}, {"message", message}};
    if (!id.empty()) event["id"] = id;
    emit(event);
}

void libraryLog(transcribe_log_level level, const char *message, void *) {
    // No debug logs: upstream debug output can contain decoded tokens.
    if (message && (level == TRANSCRIBE_LOG_LEVEL_ERROR || level == TRANSCRIBE_LOG_LEVEL_WARN)) {
        std::fputs(message, stderr);
        const size_t length = std::strlen(message);
        if (length == 0 || message[length - 1] != '\n') std::fputc('\n', stderr);
    }
}

void watchParent() {
    const pid_t parent = getppid();
    if (parent <= 1) std::_Exit(0);
#if defined(__linux__)
    // Kill even during an uninterruptible model call if the supervisor dies.
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) == 0) {
        if (getppid() != parent) std::_Exit(0);
        return;
    }
#elif defined(__APPLE__)
    const int queue = kqueue();
    struct kevent change;
    EV_SET(&change, parent, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    if (queue >= 0 && kevent(queue, &change, 1, nullptr, 0, nullptr) == 0) {
        std::thread([queue] {
            struct kevent event;
            while (kevent(queue, nullptr, 0, &event, 1, nullptr) < 0 && errno == EINTR) {}
            std::_Exit(0);
        }).detach();
        return;
    }
    if (queue >= 0) close(queue);
#endif
    std::thread([parent] {
        while (getppid() == parent) std::this_thread::sleep_for(std::chrono::seconds(1));
        std::_Exit(0);
    }).detach();
}

struct Audio {
    std::vector<float> samples;
    double duration;
    bool silent;
};

std::variant<Audio, std::string> readAudio(const std::string &path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return "The recording is missing or is not a regular file.";
    }
    const auto bytes = std::filesystem::file_size(path, error);
    if (error || bytes > 32 * 1024 * 1024) {
        return "The recording cannot be read or exceeds the 32 MB limit.";
    }

    drwav wav{};
    if (!drwav_init_file(&wav, path.c_str(), nullptr)) {
        return "The recording is not a readable WAV file.";
    }
    const auto finish = [&wav](drwav *) { drwav_uninit(&wav); };
    const std::unique_ptr<drwav, decltype(finish)> guard(&wav, finish);
    if (wav.channels != 1 || wav.sampleRate != kSampleRate) {
        return "The recording must be mono, 16 kHz WAV audio.";
    }
    if (!((wav.translatedFormatTag == 1 && wav.bitsPerSample == 16) ||
          (wav.translatedFormatTag == 3 && wav.bitsPerSample == 32))) {
        return "The recording must use PCM16 or float32 WAV samples.";
    }
    if (wav.totalPCMFrameCount < minSamples || wav.totalPCMFrameCount > maxSamples) {
        return "Record between 0.2 seconds and 3 minutes of audio.";
    }

    std::vector<float> samples(static_cast<size_t>(wav.totalPCMFrameCount));
    const auto frames = drwav_read_pcm_frames_f32(&wav, samples.size(), samples.data());
    if (frames != samples.size()) return "The recording is incomplete.";

    double squareSum = 0;
    float peak = 0;
    for (auto &sample : samples) {
        if (!std::isfinite(sample)) return "The recording contains invalid audio samples.";
        sample = std::clamp(sample, -1.0f, 1.0f);
        squareSum += static_cast<double>(sample) * sample;
        peak = std::max(peak, std::abs(sample));
    }
    // Conservative amplitude gate before Silero VAD avoids decoding flat silence.
    const bool silent = peak < 0.002f || std::sqrt(squareSum / samples.size()) < 0.0003;
    const double duration = static_cast<double>(samples.size()) / kSampleRate;
    return Audio{std::move(samples), duration, silent};
}

std::string trim(std::string text) {
    constexpr auto space = " \t\r\n";
    const auto first = text.find_first_not_of(space);
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(space) - first + 1);
}

std::optional<std::string> stringField(const json &request, const char *key) {
    const auto field = request.find(key);
    if (field == request.end() || !field->is_string()) return std::nullopt;
    const auto value = field->get<std::string>();
    if (value.find('\0') != std::string::npos) return std::nullopt;
    return value;
}

std::variant<std::vector<std::string>, std::string> vocabularyTerms(const json &request) {
    const auto field = request.find("vocabularyTerms");
    if (field == request.end()) {
        const auto prompt = request.contains("prompt") ? stringField(request, "prompt") : std::optional<std::string>("");
        if (!prompt || prompt->size() > maxPromptBytes) {
            return "Custom vocabulary must be a string of at most 8192 bytes.";
        }
        return prompt->empty() ? std::vector<std::string>{} : std::vector<std::string>{*prompt};
    }
    if (!field->is_array() || field->size() > 8192) {
        return "Vocabulary terms must be an ordered array of at most 8192 strings.";
    }
    std::vector<std::string> terms;
    std::unordered_set<std::string> seen;
    size_t bytes = 0;
    for (const auto &entry : *field) {
        if (!entry.is_string()) return "Vocabulary terms must contain only strings.";
        const auto term = entry.get<std::string>();
        if (term.empty() || term.size() > 16384 || trim(term) != term ||
            std::any_of(term.begin(), term.end(), [](unsigned char character) { return character < 32 || character == 127; })) {
            return "Vocabulary terms must be nonempty single-line text of at most 16384 bytes without surrounding whitespace.";
        }
        bytes += term.size();
        if (bytes > maxVocabularyBytes) return "Vocabulary terms exceed the 384 KB text limit.";
        if (seen.insert(term).second) terms.push_back(term);
    }
    return terms;
}

bool supportsLanguage(const transcribe_capabilities &caps, const std::string &language) {
    if (caps.n_languages <= 0 || caps.languages == nullptr) return true;
    for (int i = 0; i < caps.n_languages; ++i) {
        if (caps.languages[i] != nullptr && language == caps.languages[i]) return true;
    }
    return false;
}

int sessionThreadCount(const transcribe_model *model, int requestedThreads) {
    if (const auto device = transcribe_model_device(model)) {
        transcribe_device_info info{};
        transcribe_device_info_init(&info);
        if (transcribe_device_get_info(device, &info) == TRANSCRIBE_OK &&
            (info.device_type == TRANSCRIBE_DEVICE_TYPE_GPU ||
             info.device_type == TRANSCRIBE_DEVICE_TYPE_IGPU)) {
            // On GPU devices only the per-token decoder runs on CPU; keeping it on
            // one thread avoids spin-waiting ggml worker stalls under load.
            return 1;
        }
    }
    return requestedThreads;
}

bool runWarmup(transcribe_model *model, int sessionThreads) {
    transcribe_session_params sessionParams{};
    transcribe_session_params_init(&sessionParams);
    sessionParams.n_threads = sessionThreads;

    transcribe_session *rawSession = nullptr;
    if (transcribe_session_init(model, &sessionParams, &rawSession) != TRANSCRIBE_OK || !rawSession) {
        return false;
    }
    const std::unique_ptr<transcribe_session, decltype(&transcribe_session_free)> session(
        rawSession, transcribe_session_free);

    transcribe_run_params runParams{};
    transcribe_run_params_init(&runParams);
    runParams.timestamps = TRANSCRIBE_TIMESTAMPS_NONE;
    std::vector<float> silence(kSampleRate, 0.0f);
    const auto status = transcribe_run(session.get(), silence.data(), static_cast<int>(silence.size()), &runParams);
    return status == TRANSCRIBE_OK;
}

void transcribeRequest(transcribe_model *model,
                       const transcribe_capabilities &caps,
                       transcribe_vad_session *vad,
                       int sessionThreads,
                       const json &request) {
    const auto id = stringField(request, "id");
    if (!id || id->empty() || id->size() > 256) {
        emitError("A transcription request needs a nonempty id (up to 256 bytes).");
        return;
    }
    const auto path = stringField(request, "path");
    if (!path || path->empty() || path->size() > 4096) {
        emitError("A transcription request needs a valid WAV path.", *id);
        return;
    }
    const auto language = request.contains("language") ? stringField(request, "language") : std::optional<std::string>("en");
    if (!language || language->empty()) {
        emitError("The requested language is not supported.", *id);
        return;
    }
    if (*language != "auto" && !supportsLanguage(caps, *language)) {
        emitError("The requested language is not supported.", *id);
        return;
    }
    const auto vocabulary = vocabularyTerms(request);
    if (const auto failure = std::get_if<std::string>(&vocabulary)) {
        emitError(*failure, *id);
        return;
    }

    const auto start = Clock::now();
    auto loaded = readAudio(*path);
    if (const auto failure = std::get_if<std::string>(&loaded)) {
        emitError(*failure, *id);
        return;
    }
    auto &audio = std::get<Audio>(loaded);
    emit({{"type", "progress"}, {"id", *id}, {"value", 0.0}});

    std::string text;
    std::string detectedLanguage = *language;
    if (detectedLanguage == "auto" && !caps.supports_language_detect && caps.n_languages == 1 && caps.languages && caps.languages[0]) {
        detectedLanguage = caps.languages[0];
    }

    if (!audio.silent) {
        transcribe_vad_params vadParams{};
        transcribe_vad_params_init(&vadParams);
        vadParams.threshold = 0.5;
        vadParams.min_speech_ms = 120;
        const auto vadStatus = transcribe_vad_run(
            vad, audio.samples.data(), static_cast<int>(audio.samples.size()), &vadParams);
        if (vadStatus != TRANSCRIBE_OK) {
            emitError("Local speech detection failed. Try recording again.", *id);
            return;
        }
        transcribe_vad_result vadResult{};
        transcribe_vad_result_init(&vadResult);
        if (transcribe_vad_get_result(vad, &vadResult) != TRANSCRIBE_OK) {
            emitError("Local speech detection failed. Try recording again.", *id);
            return;
        }
        audio.silent = (vadResult.n_segments == 0);
    }

    if (!audio.silent) {
        const char *arch = transcribe_model_arch_string(model);
        if (arch && std::strcmp(arch, "parakeet") == 0) {
            // Pad trailing silence so Parakeet does not clip the final syllable
            // when capture stops immediately after speech.
            audio.samples.resize(audio.samples.size() + parakeetTailPadSamples, 0.0f);
        }

        // Recreate the session per run so scratch allocations do not accumulate
        // across long-running server lifetimes.
        transcribe_session_params sessionParams{};
        transcribe_session_params_init(&sessionParams);
        sessionParams.n_threads = sessionThreads;

        transcribe_session *rawSession = nullptr;
        if (transcribe_session_init(model, &sessionParams, &rawSession) != TRANSCRIBE_OK || !rawSession) {
            emitError("Local transcription failed. Try recording again.", *id);
            return;
        }
        const std::unique_ptr<transcribe_session, decltype(&transcribe_session_free)> session(
            rawSession, transcribe_session_free);

        transcribe_run_params runParams{};
        transcribe_run_params_init(&runParams);
        runParams.timestamps = TRANSCRIBE_TIMESTAMPS_NONE;
        runParams.language = (*language == "auto") ? nullptr : language->c_str();

        const auto &terms = std::get<std::vector<std::string>>(vocabulary);
        std::vector<const char *> vocabPtrs;
        if (!terms.empty() && transcribe_model_supports(model, TRANSCRIBE_FEATURE_VOCABULARY)) {
            vocabPtrs.reserve(terms.size());
            for (const auto &term : terms) vocabPtrs.push_back(term.c_str());
            runParams.vocabulary = vocabPtrs.data();
            runParams.n_vocabulary = static_cast<int32_t>(vocabPtrs.size());
        }

        const auto status = transcribe_run(
            session.get(), audio.samples.data(), static_cast<int>(audio.samples.size()), &runParams);
        if (status != TRANSCRIBE_OK &&
            status != TRANSCRIBE_ERR_OUTPUT_TRUNCATED &&
            status != TRANSCRIBE_ERR_OUTPUT_REPETITION) {
            emitError("Local transcription failed. Try recording again.", *id);
            return;
        }

        const char *fullText = transcribe_full_text(session.get());
        if (fullText) text = fullText;

        const char *detected = transcribe_detected_language(session.get());
        if (detected && detected[0] != '\0') {
            detectedLanguage = detected;
        }
    }

    emit({{"type", "progress"}, {"id", *id}, {"value", 1.0}});
    emit({{"type", "result"},
          {"id", *id},
          {"text", trim(std::move(text))},
          {"duration", audio.duration},
          {"elapsed", std::chrono::duration<double>(Clock::now() - start).count()},
          {"language", detectedLanguage}});
}

} // namespace

int main(int argc, char **argv) {
    std::ios::sync_with_stdio(false);
    std::string modelPath;
    std::string vadModelPath;
    int threads = static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 1u, 8u));
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        if (argument == "--help") {
            std::fputs("Usage: sotto-engine --model PATH --vad-model PATH [--threads 1..32]\nJSON lines on stdin and stdout; diagnostics only on stderr.\n", stderr);
            return 0;
        }
        if ((argument != "--model" && argument != "--vad-model" && argument != "--threads") || i + 1 >= argc) {
            emitError("Usage: sotto-engine --model PATH --vad-model PATH [--threads 1..32]");
            return 2;
        }
        const std::string value = argv[++i];
        if (argument == "--model") {
            modelPath = value;
        } else if (argument == "--vad-model") {
            vadModelPath = value;
        } else {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), threads);
            if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || threads < 1 || threads > 32) {
                emitError("The thread count must be between 1 and 32.");
                return 2;
            }
        }
    }
    std::error_code error;
    if (modelPath.empty() || !std::filesystem::is_regular_file(modelPath, error)) {
        emitError("The speech model is missing. Configure the server's speech model path.");
        return 2;
    }
    if (vadModelPath.empty() || !std::filesystem::is_regular_file(vadModelPath, error)) {
        emitError("The speech detector is missing. Configure the server's VAD model path.");
        return 2;
    }

    watchParent();
    transcribe_log_set(libraryLog, nullptr);

    transcribe_model_load_params asrLoadParams{};
    transcribe_model_load_params_init(&asrLoadParams);
    asrLoadParams.backend = TRANSCRIBE_BACKEND_AUTO;

    transcribe_model *rawModel = nullptr;
    if (transcribe_model_load_file(modelPath.c_str(), &asrLoadParams, &rawModel) != TRANSCRIBE_OK || !rawModel) {
        emitError("The model could not be loaded. Check available memory or download it again.");
        return 1;
    }
    const std::unique_ptr<transcribe_model, decltype(&transcribe_model_free)> model(
        rawModel, transcribe_model_free);
    if ((transcribe_model_roles(model.get()) & TRANSCRIBE_ROLE_ASR) == 0) {
        emitError("The configured speech model does not support speech recognition.");
        return 1;
    }
    transcribe_capabilities caps{};
    transcribe_capabilities_init(&caps);
    if (transcribe_model_get_capabilities(model.get(), &caps) != TRANSCRIBE_OK) {
        emitError("The speech model capabilities could not be read.");
        return 1;
    }

    transcribe_model_load_params vadLoadParams{};
    transcribe_model_load_params_init(&vadLoadParams);
    vadLoadParams.backend = TRANSCRIBE_BACKEND_CPU;

    transcribe_model *rawVadModel = nullptr;
    if (transcribe_model_load_file(vadModelPath.c_str(), &vadLoadParams, &rawVadModel) != TRANSCRIBE_OK || !rawVadModel) {
        emitError("The local speech detector could not load. Rebuild Sotto to restore it.");
        return 1;
    }
    const std::unique_ptr<transcribe_model, decltype(&transcribe_model_free)> vadModel(
        rawVadModel, transcribe_model_free);
    if ((transcribe_model_roles(vadModel.get()) & TRANSCRIBE_ROLE_VAD) == 0) {
        emitError("The configured VAD file is not a supported speech detector.");
        return 1;
    }

    transcribe_vad_session_params vadSessionParams{};
    transcribe_vad_session_params_init(&vadSessionParams);
    vadSessionParams.n_threads = std::min(threads, 2);

    transcribe_vad_session *rawVadSession = nullptr;
    if (transcribe_vad_session_init(vadModel.get(), &vadSessionParams, &rawVadSession) != TRANSCRIBE_OK || !rawVadSession) {
        emitError("The local speech detector could not initialize. Rebuild Sotto to restore it.");
        return 1;
    }
    const std::unique_ptr<transcribe_vad_session, decltype(&transcribe_vad_session_free)> vadSession(
        rawVadSession, transcribe_vad_session_free);

    const int sessionThreads = sessionThreadCount(model.get(), threads);
    if (!runWarmup(model.get(), sessionThreads)) {
        emitError("The speech model failed startup warm-up.");
        return 1;
    }

    const char *backend = transcribe_model_backend(model.get());
    std::string engineVersion = std::string("transcribe.cpp ") + transcribe_version();
    if (backend && backend[0] != '\0') {
        engineVersion += " (";
        engineVersion += backend;
        engineVersion += ")";
    }
    emit({{"type", "ready"}, {"engineVersion", engineVersion}});

    // Fixed-size reads prevent a malformed caller from allocating unbounded RAM.
    std::vector<char> buffer(maxRequestBytes + 1);
    while (std::cin.getline(buffer.data(), buffer.size())) {
        const auto request = json::parse(buffer.data(), nullptr, false);
        if (request.is_discarded() || !request.is_object()) {
            emitError("Expected one JSON object per line.");
            continue;
        }
        const auto type = stringField(request, "type");
        if (type == "quit") return 0;
        if (type != "transcribe") {
            emitError("Unknown request type.", stringField(request, "id").value_or(""));
            continue;
        }
        transcribeRequest(model.get(), caps, vadSession.get(), sessionThreads, request);
    }
    if (!std::cin.eof()) {
        emitError("The request exceeds the 1 MB limit.");
        return 2;
    }
    return 0;
}
