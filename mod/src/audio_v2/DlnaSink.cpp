#include <winsock2.h>
#include <ws2tcpip.h>

#include "DlnaSink.h"

#include "../AudioErrors.h"
#include "../UpnpXml.h"
#include "../WavMetadata.h"
#include "DlnaLog.h"
#include "DlnaResolve.h"

#include <windows.h>
#include <oleauto.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace ammod::audio_v2 {
namespace {

std::string Narrow(const std::wstring& text) {
    if (text.empty()) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        result.data(), bytes, nullptr, nullptr);
    return result;
}

std::wstring GuidToken() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) return L"ame-stream";
    wchar_t text[64]{};
    if (!StringFromGUID2(guid, text, static_cast<int>(std::size(text)))) {
        return L"ame-stream";
    }
    std::wstring token(text);
    token.erase(std::remove(token.begin(), token.end(), L'{'), token.end());
    token.erase(std::remove(token.begin(), token.end(), L'}'), token.end());
    token.erase(std::remove(token.begin(), token.end(), L'-'), token.end());
    return token;
}

static std::atomic<std::uint32_t> s_lastDlnaSampleRate{0};

static inline bool IsDifferentClockFamily(std::uint32_t r1, std::uint32_t r2) noexcept {
    if (r1 == 0 || r2 == 0 || r1 == r2) return false;
    return (r1 % 44100 == 0) != (r2 % 44100 == 0);
}

std::wstring FeaturesOf(const std::wstring& protocolInfo) {
    // ProtocolInfo is <network>:<operation>:<content-type>:<additional-info>.
    // The additional-info field is a ';' separated list of DLNA.ORG_* key=value
    // pairs. contentFeatures.dlna.org carries OP/CI/FLAGS/PS/WPS but NOT PN —
    // PN belongs only in the protocolInfo advertised via the DIDL <res> element.
    // Emitting PN in contentFeatures is tolerated by most renderers but rejected
    // by strict DLNA parsers, so strip it here.
    std::size_t position = 0;
    unsigned colons = 0;
    while (position < protocolInfo.size()) {
        if (protocolInfo[position] == L':') {
            if (++colons == 3) break;
        }
        ++position;
    }
    if (colons < 3) return {};
    const auto additional = protocolInfo.substr(position + 1);
    std::wstring result;
    std::size_t start = 0;
    while (start <= additional.size()) {
        const auto end = additional.find(L';', start);
        const auto token = additional.substr(
            start, end == std::wstring::npos ? std::wstring::npos : end - start);
        if (!token.empty() && token.rfind(L"DLNA.ORG_PN=", 0) != 0) {
            if (!result.empty()) result += L';';
            result += token;
        }
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return result;
}

void DlnaLog(const std::wstring& text) {
    LogDlnaLine(text);
}

// am-exclusive.ini lives next to the installed broker, which is
// %PUBLIC%\AMExclusive. The hook runs inside Apple Music, so it cannot use
// its own module path to find the file the installer wrote.
std::wstring IniPath() {
    wchar_t publicDir[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"PUBLIC", publicDir,
                                static_cast<DWORD>(std::size(publicDir))) && publicDir[0]) {
        return (std::filesystem::path(publicDir) / L"AMExclusive" /
                L"am-exclusive.ini").wstring();
    }
    wchar_t modulePath[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, modulePath, MAX_PATH)) return L"am-exclusive.ini";
    return (std::filesystem::path(modulePath).parent_path() /
            L"am-exclusive.ini").wstring();
}

std::wstring RouteAddress(const std::wstring& host) {
    const std::string narrowHost = Narrow(host);
    if (narrowHost.empty()) return {};
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* resolved = nullptr;
    if (getaddrinfo(narrowHost.c_str(), "1900", &hints, &resolved) != 0 || !resolved) {
        return {};
    }
    const SOCKET probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe == INVALID_SOCKET) {
        freeaddrinfo(resolved);
        return {};
    }
    std::wstring address;
    if (connect(probe, resolved->ai_addr, static_cast<int>(resolved->ai_addrlen)) == 0) {
        sockaddr_in local{};
        int size = sizeof(local);
        if (getsockname(probe, reinterpret_cast<sockaddr*>(&local), &size) == 0) {
            char text[64]{};
            if (inet_ntop(AF_INET, &local.sin_addr, text, sizeof(text))) {
                address.assign(text, text + std::strlen(text));
            }
        }
    }
    closesocket(probe);
    freeaddrinfo(resolved);
    return address;
}

// Process-wide reader for the "what is Apple Music playing" helper.
//
// The served WAV has to declare its total length before the first byte is
// written, and a live capture has no idea how long the track is. SMTC does,
// but querying it costs a WinRT round trip that must not happen on the audio
// path, so am_exclusive_media_control.exe runs one watcher process per
// Apple Music process and streams bounded, versioned TRACK2 metadata lines.
// The sink only ever reads a cached snapshot.
class TrackMonitor final {
public:
    struct Info final : metadata::TrackSnapshot {
        bool valid{};
        std::uint64_t stampTick{};
        std::uint32_t positionMs{};
        bool hasPosition{};
        std::uint64_t positionStampTick{};
    };

    static TrackMonitor& Instance() noexcept {
        // Intentionally leaked: the reader thread may still be running during
        // process teardown, and a static destructor would race it.
        static TrackMonitor* instance = new TrackMonitor();
        return *instance;
    }

    // Spawns the helper on first use. Safe to call from every Open.
    void EnsureStarted() noexcept {
        std::lock_guard startLock(startMutex_);
        if (running_.load(std::memory_order_acquire) || GetTickCount64() < retryAfter_) return;
        if (reader_.joinable()) reader_.join();
        if (process_) { CloseHandle(process_); process_ = nullptr; }
        if (job_) { CloseHandle(job_); job_ = nullptr; }
        retryAfter_ = GetTickCount64() + 2000;
        { std::lock_guard lock(mutex_); info_ = {}; haveLine_ = false; }
        Start();
    }

    // Returns the most recent snapshot, waiting up to waitMs for the first one
    // so the very first track of a session still gets its real duration.
    Info Snapshot(std::uint32_t waitMs) const noexcept {
        const auto deadline = GetTickCount64() + waitMs;
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (haveLine_) return info_;
            }
            if (GetTickCount64() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        std::lock_guard lock(mutex_);
        return info_;
    }

private:
    TrackMonitor() = default;

    void Start() noexcept {
        // The helper ships next to the broker (and next to the hook when the
        // hook is loaded from the install directory). Look in the module
        // directory first so a development build finds its own helper, then
        // fall back to the directory of the ini the hook already reads.
        std::vector<std::filesystem::path> candidates;
        wchar_t modulePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH)) {
            candidates.push_back(std::filesystem::path(modulePath).parent_path() /
                                 L"am_exclusive_media_control.exe");
        }
        candidates.push_back(std::filesystem::path(IniPath()).parent_path() /
                             L"am_exclusive_media_control.exe");
        std::filesystem::path helper;
        for (const auto& candidate : candidates) {
            if (std::filesystem::exists(candidate)) {
                helper = candidate;
                break;
            }
        }
        if (helper.empty()) return;
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
        HANDLE readEnd = nullptr;
        HANDLE writeEnd = nullptr;
        if (!CreatePipe(&readEnd, &writeEnd, &attributes, 0)) return;
        SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
        STARTUPINFOW startup{sizeof(startup)};
        startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        startup.hStdOutput = writeEnd;
        startup.hStdError = writeEnd;
        startup.hStdInput = nullptr;
        PROCESS_INFORMATION process{};
        std::wstring command = L"\"" + helper.wstring() + L"\" watch";
        const BOOL created = CreateProcessW(helper.c_str(), command.data(), nullptr,
                                            nullptr, TRUE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &startup, &process);
        CloseHandle(writeEnd);
        if (!created) {
            CloseHandle(readEnd);
            return;
        }
        CloseHandle(process.hThread);
        process_ = process.hProcess;
        // Kill the watcher when this process dies, so an Apple Music crash does
        // not leave a helper polling SMTC forever.
        if (HANDLE job = CreateJobObjectW(nullptr, nullptr)) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
            limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                        &limits, sizeof(limits))) {
                AssignProcessToJobObject(job, process.hProcess);
            }
            job_ = job;
        }
        running_.store(true, std::memory_order_release);
        reader_ = std::thread([this, readEnd] { ReaderMain(readEnd); });
    }

    void ReaderMain(HANDLE pipe) noexcept {
        std::string pending;
        char buffer[8192]{};
        bool discard = false;
        for (;;) {
            DWORD read = 0;
            if (!ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr) || read == 0) break;
            // Never let a corrupt helper line grow the hook process without bound.
            for (DWORD i = 0; i < read; ++i) {
                if (buffer[i] == '\n') {
                    if (!discard) ParseLine(pending);
                    pending.clear();
                    discard = false;
                } else if (!discard) {
                    if (pending.size() >= metadata::kMaxTrackLineBytes) {
                        pending.clear();
                        discard = true;
                    } else pending.push_back(buffer[i]);
                }
            }
        }
        CloseHandle(pipe);
        { std::lock_guard lock(mutex_); info_ = {}; haveLine_ = false; }
        running_.store(false, std::memory_order_release);
    }

    void ParseLine(std::string line) noexcept {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == "PULSE2") {
            std::lock_guard lock(mutex_);
            if (haveLine_) info_.stampTick = GetTickCount64();
            return;
        }
        if (line.rfind("POS2\t", 0) == 0) {
            std::uint32_t positionMs = 0;
            if (metadata::detail::ParseUnsigned(std::string_view(line).substr(5), positionMs)) {
                std::lock_guard lock(mutex_);
                const auto now = GetTickCount64();
                info_.positionMs = positionMs;
                info_.positionStampTick = now;
                info_.hasPosition = true;
            }
            return;
        }
        metadata::TrackSnapshot track;
        if (!metadata::ParseTrackLine(line, track)) return;
        std::lock_guard lock(mutex_);
        static_cast<metadata::TrackSnapshot&>(info_) = std::move(track);
        info_.stampTick = GetTickCount64();
        info_.valid = !info_.title.empty();
        info_.positionMs = 0;
        info_.positionStampTick = 0;
        info_.hasPosition = false;
        haveLine_ = true;
    }

    std::mutex startMutex_;
    std::atomic<bool> running_{false};
    std::uint64_t retryAfter_{};
    mutable std::mutex mutex_;
    Info info_{};
    bool haveLine_{};
    HANDLE process_{};
    HANDLE job_{};
    std::thread reader_;
};

} // namespace

DlnaPlaybackPosition CurrentDlnaPlaybackPosition() noexcept {
    auto& monitor = TrackMonitor::Instance();
    monitor.EnsureStarted();
    const auto info = monitor.Snapshot(0);
    if (!info.hasPosition || GetTickCount64() - info.positionStampTick > 1500) return {};
    return {info.positionMs, info.positionStampTick, true};
}

DlnaSink::~DlnaSink() {
    Close();
    for (auto& entry : retiredSessions_) {
        if (entry.first) server_.RemoveSession(entry.first->Token());
    }
    retiredSessions_.clear();
    server_.Stop();
}

void DlnaSink::RecordError(HRESULT error) noexcept {
    lastError_.store(FAILED(error) ? error : E_FAIL, std::memory_order_release);
    state_.store(AudioSinkState::Faulted, std::memory_order_release);
}

std::wstring DlnaSink::AdvertiseAddress(const std::wstring& deviceHost) const noexcept {
    return RouteAddress(deviceHost);
}

bool DlnaSink::BuildFormatCandidates(const std::wstring& sinkProtocolInfo) noexcept {
    struct Candidate final {
        std::uint32_t rate;
        std::uint16_t bits;
    };
    const auto sourceRate = params_.format.sampleRate;
    const auto sourceBits = EffectiveSourceValidBits(params_.format);
    const auto preferredBits = static_cast<std::uint16_t>(
        sourceBits == 16 ? 16 : (sourceBits >= 24 ? 24 : 16));
    std::vector<Candidate> candidates;
    auto add = [&candidates](std::uint32_t rate, std::uint16_t bits) {
        if (rate < 8000 || rate > 192000 || bits == 0 || bits > 24) return;
        for (const auto& existing : candidates) {
            if (existing.rate == rate && existing.bits == bits) return;
        }
        candidates.push_back({rate, bits});
    };
    // Source rate and source precision first: this is the bit-perfect path.
    add(sourceRate, preferredBits);
    if (preferredBits == 16) add(sourceRate, 24);
    else add(sourceRate, 16);
    if (params_.allowResampling) {
        for (const auto rate : {192000u, 176400u, 96000u, 88200u, 48000u, 44100u}) {
            if (rate == sourceRate) continue;
            add(rate, preferredBits);
            if (preferredBits == 16) add(rate, 24);
            else add(rate, 16);
        }
    }
    formatCandidates_.clear();
    // A renderer that answers GetProtocolInfo with an empty Sink has told us
    // nothing. Treating that as "no raw PCM support" would silently force the
    // WAV path forever, which is exactly what a strict parser rejects. An
    // unknown sink therefore admits both paths, and the LPCM-first ordering
    // below decides which is tried first.
    const bool sinkUnknown = sinkProtocolInfo.empty();
    const bool isFlacShape = DlnaStreamShapeUsesFlac(shape_);
    if (isFlacShape) {
        for (const auto& candidate : candidates) {
            const bool flacAllowed = sinkUnknown ||
                DlnaControlClient::ProtocolAllows(sinkProtocolInfo, shape_, candidate.rate,
                                                  candidate.bits, 2);
            if (!flacAllowed) continue;
            PcmFormat format = params_.format;
            format.sampleRate = candidate.rate;
            format.validBits = candidate.bits;
            format.containerBits = candidate.bits;
            format.encoding = PcmEncoding::SignedInteger;
            format.interleaved = true;
            if (!IsValidEndpointFormat(format, true)) continue;
            formatCandidates_.emplace_back(format, false);
        }
    } else {
        // Rank every candidate twice: bare LPCM (audio/L16, audio/L24) first, WAV
        // as the fallback. WAV needs a RIFF container whose length is unknown for
        // a live stream, which is exactly the shape many renderers mishandle, so it
        // is only offered when the device declares no raw PCM support.
        for (const bool preferWav : {false, true}) {
            for (const auto& candidate : candidates) {
                const bool wavAllowed = sinkUnknown ||
                    DlnaControlClient::ProtocolAllows(sinkProtocolInfo, true, candidate.rate,
                                                      candidate.bits, 2);
                const bool pcmAllowed = sinkUnknown ||
                    DlnaControlClient::ProtocolAllows(sinkProtocolInfo, false, candidate.rate,
                                                      candidate.bits, 2);
                const bool allowed = preferWav ? wavAllowed : pcmAllowed;
                if (!allowed) continue;
                PcmFormat format = params_.format;
                format.sampleRate = candidate.rate;
                format.validBits = candidate.bits;
                format.containerBits = candidate.bits;
                format.encoding = PcmEncoding::SignedInteger;
                format.interleaved = true;
                if (!IsValidEndpointFormat(format, true)) continue;
                formatCandidates_.emplace_back(format, preferWav);
            }
        }
    }
    if (formatCandidates_.empty()) return false;
    formatIndex_ = 0;
    format_ = formatCandidates_.front().first;
    wav_ = DlnaStreamShapeUsesWavContainer(shape_);
    converted_ = RequiresPcmConversion(params_.format, format_);
    return true;
}

bool DlnaSink::SetupStream() noexcept {
    // ProducerMain may have exited already, so its cleanup loop is gone.
    // Release only retired sessions whose grace period has elapsed; a session
    // retired at the immediately preceding track change keeps its connection
    // alive until the renderer has drained all bytes.
    if (!retiredSessions_.empty()) {
        const auto now = GetTickCount64();
        for (auto it = retiredSessions_.begin(); it != retiredSessions_.end();) {
            if (now >= it->second) {
                if (it->first) server_.RemoveSession(it->first->Token());
                it = retiredSessions_.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (shape_ != DlnaStreamShape::FlacLive && !liveAlias_.empty()) {
        server_.RemoveAlias(liveAlias_);
        liveAlias_.clear();
    }
    // Retire any prior session across all shapes (FlacLive, FlacFile, WavFile)
    // with a generous 60-second grace period.
    // NEVER call CloseStream() / RemoveSession() here: the renderer is actively
    // streaming the tail of the current track and may issue Range resume requests
    // if a connection drops. Aborting here is the exact defect that caused
    // "tail cut off" and "HTTP 410 unknown token".
    std::uint64_t earliestStart = 0;
    if (session_) {
        // A prefetch GET can arrive before the previous track is audible to
        // its end. Never count that overlap as time already played.
        const auto anchor = session_->AndroidReadyTick();
        const auto now = GetTickCount64();
        if (anchor && session_->EndOfStream() && anchor + prevTrackDurationMs_ > now)
            earliestStart = std::min<std::uint64_t>(anchor + prevTrackDurationMs_, now + 5500);
        retiredSessions_.emplace_back(session_, GetTickCount64() + 300000);
        session_.reset();
    }
    chunkFrames_ = std::min<std::uint32_t>(
        std::max<std::uint32_t>(format_.sampleRate / 50u, 256u), 4096u);
    if (!server_.Running()) {
        const auto host = DlnaControlClient::HostFromLocation(target_.location);
        // [dlna] bind_interface pins the advertised/bound address. Only needed
        // on machines with several NICs (wired + Wi-Fi), where the automatic
        // route lookup can pick the one the renderer cannot reach.
        wchar_t bindAddress[64]{};
        GetPrivateProfileStringW(L"dlna", L"bind_interface", L"", bindAddress,
                                 static_cast<DWORD>(std::size(bindAddress)),
                                 IniPath().c_str());
        advertiseIp_ = bindAddress[0] != L'\0' ? std::wstring(bindAddress)
                                               : AdvertiseAddress(host);
        if (advertiseIp_.empty()) return false;
        std::wstring error;
        std::uint16_t port = 0;
        if (!server_.Start(advertiseIp_, port, error)) return false;
    }
    if (artworkUrl_.empty() && !trackMetadata_.artwork.empty()) {
        artworkUrl_ = server_.AddArtwork(trackMetadata_.artwork, trackMetadata_.artworkMime);
    }
    const auto fullMs = trackDurationMsExact_ ? trackDurationMsExact_ : streamSeconds_ * 1000u;
    const auto frames = DlnaRemainingFrames(fullMs, streamStartPositionMs_, format_.sampleRate);
    // Some file decoders seek to sample zero on open. Limit nonzero packet
    // timestamps to the phone's OpenHome FLAC route.
    const bool phoneTimeline = target_.openHome && shape_ == DlnaStreamShape::FlacFile &&
        target_.friendlyName.find(L"BubbleUPnP") != std::wstring::npos;
    const auto firstSample = phoneTimeline
        ? static_cast<std::uint64_t>(streamStartPositionMs_) * format_.sampleRate / 1000 : 0;
    if (DlnaStreamShapeUsesFlac(shape_)) {
        const bool file = shape_ == DlnaStreamShape::FlacFile;
        flac_.Reset(format_.sampleRate, format_.channels, format_.containerBits,
                    file, file ? frames : 0, firstSample);
    }
    // Renderers disagree about the WAV MIME spelling and several only accept
    // the one they advertise. Pick theirs when they name exactly one.
    std::wstring wireMime;
    if (shape_ == DlnaStreamShape::WavFile && !sinkProtocolInfoText_.empty()) {
        const bool plain = sinkProtocolInfoText_.find(L"audio/wav") != std::wstring::npos;
        const bool xWav = sinkProtocolInfoText_.find(L"audio/x-wav") != std::wstring::npos;
        const bool wave = sinkProtocolInfoText_.find(L"audio/wave") != std::wstring::npos;
        if (!plain && xWav) wireMime = L"audio/x-wav";
        else if (!plain && wave) wireMime = L"audio/wave";
    }
    protocolInfo_ = DlnaControlClient::ProtocolInfoFor(shape_, format_, converted_);
    contentFeatures_ = FeaturesOf(protocolInfo_);
    // DLNA's contentFeatures normally opens with a profile name. WAV has no
    // registered profile, but strict renderers still expect the field, so the
    // widely used "WAV" spelling is added when the protocolInfo carries none.
    if (shape_ == DlnaStreamShape::WavFile &&
        contentFeatures_.find(L"DLNA.ORG_PN=") == std::wstring::npos) {
        contentFeatures_ = L"DLNA.ORG_PN=WAV;" + contentFeatures_;
    }
    // Echo the capability decision once per stream so a failing renderer can be
    // diagnosed from the log alone: raw PCM vs WAV fallback, and which
    // protocolInfo entries the device actually advertised.
    DlnaLog(L"format decided wav=" + std::to_wstring(wav_) + L" rate=" +
            std::to_wstring(format_.sampleRate) + L" bits=" +
            std::to_wstring(format_.containerBits) + L" converted=" +
            std::to_wstring(converted_) + L" sinkUnknown=" +
            std::to_wstring(sinkProtocolInfoText_.empty() ? 1 : 0) +
            L" byteOrder=" + std::wstring(wav_ ? L"little" :
                                          bigEndianPcm_ ? L"big" : L"little") +
            L" protocolInfo=" + protocolInfo_ +
            L" sinkProtocolInfo=" + sinkProtocolInfoText_);
    const auto bytesPerSecond = static_cast<std::uint64_t>(format_.sampleRate) *
        static_cast<std::uint64_t>(format_.channels) * (format_.containerBits / 8u);
    // Only the suffix exists on the wire. Keep the full duration in DIDL.
    if (shape_ == DlnaStreamShape::FlacLive) {
        totalBytes_ = 0;
    } else if (shape_ == DlnaStreamShape::FlacFile) {
        totalBytes_ = FlacEncoder::VerbatimSize(format_.sampleRate, format_.channels,
                                                format_.containerBits, frames, firstSample);
    } else {
        totalBytes_ = DlnaStreamSession::kWavHeaderBytes +
            frames * format_.channels * (format_.containerBits / 8u);
        // Keep the 32-bit RIFF data size representable.
        totalBytes_ = std::min<std::uint64_t>(totalBytes_, 0x7FFF0000ull);
    }
    const auto capacity = static_cast<std::uint32_t>(std::min<std::uint64_t>(
        std::max<std::uint64_t>(bytesPerSecond * ringSeconds_, 1024u * 1024u),
        32u * 1024u * 1024u));
    const auto token = GuidToken();
    if (!wireMime.empty()) {
        DlnaLog(L"wav mime follows the renderer: " + wireMime);
    }
    // Opt-in renderer compatibility: SMTC text is frozen into this track's WAV
    // prefix before publishing its URL. PCM and non-WAV shapes are unchanged.
    std::vector<BYTE> wavMetadata;
    if (shape_ == DlnaStreamShape::WavFile &&
        GetPrivateProfileIntW(L"dlna", L"wav_id3_metadata", 1, IniPath().c_str()) != 0) {
        wavMetadata = metadata::BuildWavId3Chunk(trackMetadata_.title,
                                                trackMetadata_.artist,
                                                trackMetadata_.album);
    }
    session_ = std::make_shared<DlnaStreamSession>(token, format_, shape_, capacity,
                                                   contentFeatures_, totalBytes_, std::move(wavMetadata));
    // The constructor receives the legacy 44 + PCM length, and adds only an
    // accepted immutable tag. DIDL, HTTP ranges and RIFF must agree on this total.
    totalBytes_ = session_->TotalBytes();
    if (shape_ == DlnaStreamShape::WavFile) {
        DlnaLog(L"wav prefix bytes=" + std::to_wstring(session_->HeaderBytes()) +
                L" total=" + std::to_wstring(totalBytes_));
    }
    if (!wireMime.empty()) session_->SetMime(wireMime);
    if (bufferMs_ <= 1000 && DlnaStreamShapeIsFile(shape_)) {
        session_->EnableAndroidStartup(frames, earliestStart, DlnaStartupWindowMs(seekRestart_));
    }
    server_.AddSession(session_);
    publishedSession_.store(session_, std::memory_order_release);
    if (shape_ == DlnaStreamShape::FlacLive) {
        // The alias is minted once per sink open so the URL the playlist
        // learned stays valid for the whole session; only the session behind
        // it rotates per track. The old session is already sealed EOS when
        // this re-points, so any in-flight GET drains cleanly and the next
        // GET lands on the new one.
        if (liveAlias_.empty()) liveAlias_ = L"live" + GuidToken();
        server_.SetAliasSession(liveAlias_, session_);
    }
    // Auto-advance boundary for this session: the EXACT frame count of the
    // track, not the declared entity length (which carries headroom and only
    // caps what the HTTP layer may send). Reaching this count without a
    // source EOF means the next track has already started inside the same
    // Apple Music graph. Frames past the boundary belong to the next track
    // and are appended to the next session, so the renderer hears an
    // unbroken stream no matter how accurate the SMTC length was.
    sessionFramesProduced_ = 0;
    recoveryStarted_ = recoveryDone_ = false;
    queuedFile_ = false;
    if (shape_ == DlnaStreamShape::FlacLive && trackDurationMsExact_ == 0) {
        // With follow_track_duration=0 there is no real per-track boundary.
        // stream_seconds is only a fallback declaration length, not a reason
        // to reconnect a close-delimited live stream every 30 minutes. Keep
        // the session continuous until a graph change or the real source EOF.
        trackFramesExact_ = 0;
        DlnaLog(L"live fixed-duration rollover disabled");
    } else {
        trackFramesExact_ = frames;
    }
    // The HTTP reader thread and the producer both walk this ring; pinning it
    // keeps either of them from taking a page fault mid-transfer.
    DlnaLog(L"stream ring=" + std::to_wstring(capacity / 1024u) + L"KB locked=" +
            std::to_wstring(session_->LockMemory() ? 1 : 0));
    if (shape_ == DlnaStreamShape::FlacLive) {
        streamUrl_ = server_.BaseUrl() + L"/ame/" + liveAlias_ + L".flac";
    } else {
        streamUrl_ = server_.BaseUrl() + L"/ame/" + token +
            (shape_ == DlnaStreamShape::FlacFile ? L".flac" : L".wav");
    }
    return true;
}

void DlnaSink::CloseStream() noexcept {
    publishedSession_.store(nullptr, std::memory_order_release);
    // Session-only teardown. The HTTP server stays up so format retries can
    // reuse the same bound port; Close() is responsible for the full stop.
    // The live alias deliberately survives: a mid-playback GET on the old
    // alias must keep resolving (to the sealed old session, which reports EOS
    // immediately) until the new session re-points it.
    // Retire with a generous 60-second grace period instead of immediately
    // aborting and erasing the token, so in-flight HTTP reads drain smoothly.
    if (session_) {
        retiredSessions_.emplace_back(session_, GetTickCount64() + 300000);
        session_.reset();
    }
}

void DlnaSink::NotifyNextTrack() noexcept {
    externalTrackBoundaryPending_.store(true, std::memory_order_release);
}

void DlnaSink::RefreshTrackDurationFromSmtc(const std::wstring& previousTitle,
                                            bool fastTrackChange) noexcept {
    wchar_t value[16]{};
    GetPrivateProfileStringW(L"dlna", L"follow_track_duration", L"1", value,
                             static_cast<DWORD>(std::size(value)), IniPath().c_str());
    const bool followDuration = _wtoi(value) != 0;
    const bool fastFile = bufferMs_ <= 1000 && DlnaStreamShapeIsFile(shape_);
    const auto notBefore = seekRestart_ && params_.seekCommitTick
        ? params_.seekCommitTick : GetTickCount64() + (fastFile ? 1 : 300);
    auto& monitor = TrackMonitor::Instance();
    monitor.EnsureStarted();
    auto info = monitor.Snapshot(fastTrackChange ? 200u : 500u);
    // Open/seek clears the per-sink identity. Do not mistake a cached previous
    // item for the new one; require a bounded helper poll after this boundary.
    if (previousTitle.empty()) {
        const auto pollDeadline = GetTickCount64() + 600;
        while ((info.stampTick < notBefore || (seekRestart_ && info.positionStampTick < notBefore)) &&
               GetTickCount64() < pollDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            info = monitor.Snapshot(0);
        }
    }
    const auto& previous = trackMetadata_;
    // The source can be several seconds ahead of the system title. Do not
    // publish a 600 s placeholder after a single stale poll. The old HTTP
    // session keeps serving the tail while these first successor frames stay
    // in the source queue. Bound the wait by the capture capacity at high rates.
    const auto waitBegin = GetTickCount64();
    const auto metadataWait = fastFile && followDuration ?
        std::min(5500u, 700000000u / std::max(1u, params_.format.sampleRate)) :
        (fastTrackChange ? 400u : 600u);
    const auto deadline = GetTickCount64() + metadataWait;
    if (!previousTitle.empty()) {
        // Compare full identity, not duration/title alone (same-length tracks,
        // covers of the same song and different albums are all common).
        while ((!info.valid || metadata::SameTrack(info, previous) ||
                (followDuration && !info.durationMs)) &&
               GetTickCount64() < deadline) {
            if (producerStop_.load(std::memory_order_acquire)) return;
            if (params_.dlnaStartupClock && params_.dlnaStartupClock->queueHigh.load(
                    std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            info = monitor.Snapshot(0);
        }
    }
    const auto isFresh = [&](const auto& candidate) {
        return candidate.valid && GetTickCount64() - candidate.stampTick < 15000 &&
            (previousTitle.empty() ? candidate.stampTick >= notBefore
                                   : !metadata::SameTrack(candidate, previous));
    };
    bool fresh = isFresh(info);
    // Give SMTC's thumbnail a small bounded window before publishing the item.
    // Never restart the renderer just to update a late image. A missing cover
    // is safer than accidentally binding the previous track's artwork.
    if (fresh && info.artwork.empty() && (!fastFile ||
            (previousTitle.empty() && followDuration && !info.durationMs))) {
        const auto artDeadline = GetTickCount64() + 1200u;
        while (GetTickCount64() < artDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            auto next = monitor.Snapshot(0);
            if (!previousTitle.empty() && producerStop_.load(std::memory_order_acquire)) return;
            // Recheck the boundary predicate after every poll: a valid but
            // previous-track snapshot must not replace this candidate.
            if (!isFresh(next)) {
                fresh = false;
                break;
            }
            // SMTC can enrich duration/artist/album after the title. Adopt the
            // latest complete candidate within the same deadline, not fallback.
            info = std::move(next);
            if (!info.artwork.empty() || (fastFile && info.durationMs)) break;
        }
    }
    fresh = fresh && isFresh(info);
    if (!previousTitle.empty()) {
        previousMetadata_ = std::move(trackMetadata_);
        previousMetadata_.artwork.clear();
    }
    trackMetadata_ = fresh ? static_cast<const metadata::TrackSnapshot&>(info)
                           : metadata::TrackSnapshot{};
    artworkUrl_.clear();
    lastTrackTitle_ = fresh ? info.title : std::wstring();
    trackDurationMsExact_ = 0;
    if (followDuration && fresh && info.durationMs > 0 &&
        info.durationMs <= 4ull * 3600ull * 1000ull) {
        streamSeconds_ = (info.durationMs + 999u) / 1000u;
        trackDurationMsExact_ = info.durationMs;
    } else if (followDuration) {
        wchar_t fallback[16]{};
        GetPrivateProfileStringW(L"dlna", L"stream_seconds", L"600", fallback,
                                 static_cast<DWORD>(std::size(fallback)), IniPath().c_str());
        streamSeconds_ = static_cast<std::uint32_t>(std::clamp(_wtoi(fallback), 30, 7200));
    }
    awaitingDuration_ = followDuration && !trackDurationMsExact_;
    nextMetadataPoll_ = 0;
    DlnaLog(L"SMTC metadata bound valid=" + std::to_wstring(fresh ? 1 : 0) +
            L" artworkBytes=" + std::to_wstring(trackMetadata_.artwork.size()) +
            L" durationMs=" + std::to_wstring(trackDurationMsExact_) +
            L" waitMs=" + std::to_wstring(GetTickCount64() - waitBegin));
}

void DlnaSink::TryLateDuration() noexcept {
    const auto now = GetTickCount64();
    if (!awaitingDuration_ || now < nextMetadataPoll_) return;
    nextMetadataPoll_ = now + 100;
    auto& monitor = TrackMonitor::Instance();
    monitor.EnsureStarted();
    auto info = monitor.Snapshot(0);
    if (!info.valid || now > info.stampTick + 1500 || !info.durationMs ||
        info.durationMs > 4ull * 3600 * 1000 || metadata::SameTrack(info, previousMetadata_)) return;
    // A title published without a length may subsequently acquire one. Never
    // attach a different song's duration to an already identified file.
    if (!trackMetadata_.title.empty() && trackMetadata_.title != info.title) return;
    const auto frames = DlnaRemainingFrames(info.durationMs, streamStartPositionMs_, format_.sampleRate);
    if (!frames || frames <= sessionFramesProduced_ || (trackFramesExact_ && frames > trackFramesExact_))
        return; // HTTP length is immutable. Never truncate or retroactively split sent PCM.
    trackDurationMsExact_ = info.durationMs;
    trackFramesExact_ = frames;
    lastTrackTitle_ = info.title;
    trackMetadata_ = std::move(info);
    awaitingDuration_ = false;
    DlnaLog(L"SMTC late durationMs=" + std::to_wstring(trackDurationMsExact_) +
            L" produced=" + std::to_wstring(sessionFramesProduced_) + L" exact=" + std::to_wstring(frames));
}

bool DlnaSink::AdvanceToNextTrack() noexcept {
    // Seal the current session first: the HTTP layer stops feeding once the
    // exact track bytes are sent (endedByStream), leaving the renderer with
    // the complete track. The producer's source has NOT ended - Apple Music
    // is already decoding the next track into the same graph - so
    // endOfStreamSubmitted_ deliberately stays false and the runtime keeps
    // this sink alive.
    if (session_) {
        // If FlacFile produced fewer frames than trackFramesExact_, pad tail silence
        // so that the emitted FLAC exactly reaches the promised totalBytes_ (Content-Length).
        // This ensures the renderer receives 100% of the declared bytes and transitions naturally
        // without issuing Range 410 requests or cutting off audible audio.
        if (shape_ == DlnaStreamShape::FlacFile && trackFramesExact_ != 0 &&
            sessionFramesProduced_ < trackFramesExact_) {
            const auto missingFrames = trackFramesExact_ - sessionFramesProduced_;
            if (missingFrames > 0 && missingFrames <= static_cast<std::uint64_t>(format_.sampleRate) * 30ull) {
                DlnaLog(L"padding auto-advance tail silence frames=" + std::to_wstring(missingFrames) +
                        L" produced=" + std::to_wstring(sessionFramesProduced_) +
                        L" exact=" + std::to_wstring(trackFramesExact_));
                std::vector<std::int32_t> silence(chunkFrames_ * format_.channels, 0);
                std::uint64_t padLeft = missingFrames;
                std::vector<BYTE> padPacked;
                while (padLeft > 0 && !producerStop_.load(std::memory_order_acquire)) {
                    const auto cur = static_cast<std::uint32_t>(std::min<std::uint64_t>(padLeft, chunkFrames_));
                    if (!PackChunk(silence.data(), cur, false, padPacked)) break;
                    if (!session_->Append(padPacked.data(), padPacked.size(), false)) break;
                    sessionFramesProduced_ += cur;
                    padLeft -= cur;
                }
            }
        }
        FlushEncoderTail();
        if (shape_ != DlnaStreamShape::FlacLive) {
            // Live: no EOS. The renderer would treat the EOF as a broken
            // connection and resume with a Range request instead of accepting
            // the switch; the SeekId below closes the old connection instead.
            (void)session_->Append(nullptr, 0, true);
        }
    }
    // No waiting for the renderer here: the gentle queueing path hands the
    // next URL to the playlist while the current track is still playing, and
    // any bytes the renderer has not pulled yet stay available on the old
    // session's open connections. Blocking the producer would only build up
    // the capture queue for nothing.
    if (producerStop_.load(std::memory_order_acquire)) return false;
    prevTrackDurationMs_ = trackDurationMsExact_
        ? DlnaRemainingDurationMs(trackDurationMsExact_, streamStartPositionMs_)
        : (format_.sampleRate ? static_cast<std::uint32_t>(sessionFramesProduced_ * 1000ull / format_.sampleRate) : 0u);
    // A late duration can fix the PCM cut point, but a file already announced
    // as 600 seconds cannot change its HTTP length. It may never auto-advance.
    shortPredecessor_.reset();
    if (DlnaStreamShapeIsFile(shape_) && target_.openHome && lastOpenHomeId_ &&
        !target_.openHomeTime.empty() && session_ &&
        session_->TotalBytes() > session_->BytesWritten() + session_->HeaderBytes()) {
        shortPredecessor_ = session_;
        shortPredecessorId_ = lastOpenHomeId_;
        nextTailCheck_ = GetTickCount64() + 250;
    }
    const auto previousTitle = lastTrackTitle_;
    streamStartPositionMs_ = 0;
    seekRestart_ = false;
    if (!params_.streamSeconds)
        RefreshTrackDurationFromSmtc(previousTitle, shape_ == DlnaStreamShape::FlacLive);
    if (producerStop_.load(std::memory_order_acquire)) return false;
    if (!SetupStream()) {
        DlnaLog(L"auto-advance: stream setup failed");
        return false;
    }
    DlnaLog(L"auto-advance: next track session url=" + streamUrl_);
    return AppendNextTrackToDevice();
}

void DlnaSink::CheckShortPredecessor() noexcept {
    // Never seek on a timer alone. Require contiguous delivery, the phone's
    // playout clock at the real end, and the original playlist item still active.
    const auto now = GetTickCount64();
    if (!shortPredecessor_ || now < nextTailCheck_ || !shortPredecessor_->AllPayloadSent()) return;
    const auto nextId = lastOpenHomeId_.load(std::memory_order_acquire);
    if (!nextId || nextId == shortPredecessorId_) {
        shortPredecessor_.reset();
        return;
    }
    nextTailCheck_ = now + 1000;
    std::uint32_t position{}, duration{}, id{};
    std::wstring error, state;
    if (!control_.OpenHomePlaylistId(target_, id, error)) return;
    if (id != shortPredecessorId_) {
        shortPredecessor_.reset();
        return;
    }
    if (!control_.OpenHomeTime(target_, position, duration, error)) return;
    const auto played = static_cast<std::uint64_t>(position) * 1000;
    if (played < prevTrackDurationMs_) {
        nextTailCheck_ = now + std::min<std::uint64_t>(prevTrackDurationMs_ - played + 250, 4000);
        return;
    }
    if (!control_.OpenHomePlaylistTransportState(target_, state, error) ||
        _wcsicmp(state.c_str(), L"Playing") != 0 ||
        !control_.OpenHomePlaylistId(target_, id, error) || id != shortPredecessorId_ ||
        producerStop_.load(std::memory_order_acquire) || producerPaused_.load(std::memory_order_acquire)) return;
    if (control_.OpenHomeSeekId(target_, nextId, error)) {
        DlnaLog(L"late duration tail played, advanced id=" + std::to_wstring(nextId) +
                L" deviceSeconds=" + std::to_wstring(position));
        shortPredecessor_.reset();
        pendingPlayDeadlineTick_ = GetTickCount64() + 1200;
    }
}

static bool OpenHomeBusy(const std::wstring& reason) noexcept {
    return reason.find(L"Failed to acquire lock") != std::wstring::npos ||
           reason.find(L"error=12002") != std::wstring::npos;
}

template<typename Operation>
static bool RetryOpenHomeLock(Operation operation, std::wstring& reason, const wchar_t* name) noexcept {
    // A timeout can mean a committed Insert or Play with a lost reply.
    // Only an explicit lock rejection guarantees that replay is safe.
    for (unsigned attempt = 0; ; ++attempt) {
        reason.clear();
        if (operation(reason)) return true;
        if (attempt == 2 || reason.find(L"Failed to acquire lock") == std::wstring::npos) return false;
        DlnaLog(std::wstring(L"openhome lock retry ") + name + L" attempt=" + std::to_wstring(attempt + 1));
        Sleep(150u * (attempt + 1));
    }
}

bool DlnaSink::AppendNextTrackToDevice() noexcept {
    // Gentle gapless queueing: insert the next track right after the one the
    // renderer is playing and DON'T touch transport state. The renderer
    // finishes the current track (it already holds or is pulling all of its
    // bytes) and rolls into the queued URL on its own, which is the OpenHome
    // playlist's core contract. Stopping or re-Playing here would discard
    // the renderer's buffered tail - the audible "next track loses its first
    // seconds" failure.
    if (target_.openHome && !target_.openHomePlaylist.empty() &&
        lastOpenHomeId_ != 0) {
        // Live mode queues the SAME URL with fresh metadata: the playlist
        // advances to it when the current connection cleanly EOFs, and the
        // alias resolves to the new track's session on the re-GET. File mode
        // queues the new session's own URL.
        const auto didl = BuildStreamDidl();
        std::wstring error;
        std::uint32_t newId = 0;
        if (RetryOpenHomeLock([&](std::wstring& reason) {
                return control_.OpenHomeInsert(target_, lastOpenHomeId_, streamUrl_, didl, newId, reason);
            }, error, L"successor Insert")) {
            DlnaLog(L"auto-advance queued afterId=" + std::to_wstring(lastOpenHomeId_) +
                    L" newId=" + std::to_wstring(newId) + L" url=" + streamUrl_);
            openHomeHistoryIds_.push_back(lastOpenHomeId_);
            lastOpenHomeId_ = newId;
            queuedFile_ = DlnaStreamShapeIsFile(shape_);

            // Clean up older items so the device playlist does not accumulate unbounded entries.
            while (openHomeHistoryIds_.size() > 2) {
                const auto oldId = openHomeHistoryIds_.front();
                openHomeHistoryIds_.erase(openHomeHistoryIds_.begin());
                std::wstring delErr;
                if (!control_.OpenHomeDelete(target_, oldId, delErr)) {
                    DlnaLog(L"openhome old item cleanup failed id=" + std::to_wstring(oldId) +
                            L" reason=" + delErr);
                }
            }

            if (shape_ == DlnaStreamShape::FlacLive) {
                // The renderer will not advance on its own: a live body has no
                // length, so it would sit on the current item forever. Move the
                // playlist to the new item ourselves; the renderer then drops
                // the old connection (no EOF, no resume Range) and pulls the
                // new session.
                std::wstring seekError;
                if (control_.OpenHomeSeekId(target_, newId, seekError)) {
                    DlnaLog(L"live: playlist switched to id=" + std::to_wstring(newId));
                    pendingPlayDeadlineTick_ = 0;
                    return true;
                }
                controlFailures_.fetch_add(1, std::memory_order_relaxed);
                DlnaLog(L"live: SeekId failed, forcing full send device=" +
                        target_.friendlyName + L" reason=" + seekError);
                return SendStreamToDevice();
            }
            // Watchdog: if the renderer does not start pulling the queued
            // track within this window (no auto-continuation), escalate to an
            // explicit Play. Checked from the producer loop, never blocking.
            // We are already at the previous track's end. Poll only if the
            // renderer hasn't requested this item. A playing tail wins.
            pendingPlayDeadlineTick_ = GetTickCount64() + 1200;
            return true;
        }
        controlFailures_.fetch_add(1, std::memory_order_relaxed);
        DlnaLog(L"auto-advance queue failed device=" +
                target_.friendlyName + L" reason=" + error);
        if (DlnaStreamShapeIsFile(shape_)) {
            // An Insert failure says nothing about the old item's playout.
            // The watchdog may replace it only after a confirmed Stop.
            lastOpenHomeId_ = 0;
            pendingPlayDeadlineTick_ = GetTickCount64() + 500;
            return true;
        }
    }
    // Plain AVTransport renderers: if SetNextAVTransportURI is supported,
    // queue the new URL ahead of time so the renderer seamlessly rolls over
    // without interrupting the current track's playback tail.
    if (target_.avTransport && target_.nextUri && !target_.avTransportControl.empty()) {
        const auto didl = BuildStreamDidl();
        std::wstring nextError;
        if (control_.SetNextAvTransportUri(target_, streamUrl_, didl, nextError)) {
            DlnaLog(L"auto-advance: queued SetNextAVTransportURI url=" + streamUrl_);
            const auto leadMs = std::max<std::uint64_t>(prevTrackDurationMs_, 25000ULL) + 15000ULL;
            pendingPlayDeadlineTick_ = GetTickCount64() + leadMs;
            return true;
        }
        DlnaLog(L"SetNextAVTransportURI failed, falling back to immediate send: " + nextError);
    }
    return SendStreamToDevice();
}

bool DlnaSink::TryNextFormat() noexcept {
    if (formatIndex_ + 1 >= formatCandidates_.size()) return false;
    ++formatIndex_;
    format_ = formatCandidates_[formatIndex_].first;
    wav_ = DlnaStreamShapeUsesWavContainer(shape_);
    converted_ = RequiresPcmConversion(params_.format, format_);
    return SetupStream();
}

bool DlnaSink::WaitForFirstGet(std::uint32_t timeoutMs) noexcept {
    if (!session_) return false;
    const auto deadline = GetTickCount64() + timeoutMs;
    // Gate on "a reader was created" rather than "bytes were served". The old
    // BytesServed check required the whole producer -> ring -> reader chain to
    // deliver within the timeout, which made WAV-mode attempts fail even though
    // the renderer had connected and the RIFF header had already been sent
    // (SendChunk does not touch bytesServed_). ReadersCreated is bumped in
    // NewReader the moment an HTTP handler accepts a GET.
    while (GetTickCount64() < deadline) {
        if (session_->ReadersCreated() != 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return session_->ReadersCreated() != 0;
}

HRESULT DlnaSink::Open(const AudioSinkOpenParams& params) noexcept {
    Close();
    naturalEosDelayCancel_.store(false, std::memory_order_release);
    seekRestart_ = params.seekRestart;
    resyncDelayMs_ = static_cast<std::uint32_t>(GetPrivateProfileIntW(
        L"dlna", L"resync_delay_ms", 200, IniPath().c_str()));
    if (!IsValidFormat(params.format)) return E_INVALIDARG;
    // [dlna] pcm_byte_order=little is a compatibility escape hatch for
    // renderers that ignore RFC 3551/3190. Anything else keeps big-endian.
    {
        wchar_t value[16]{};
        GetPrivateProfileStringW(L"dlna", L"pcm_byte_order", L"big", value,
                                 static_cast<DWORD>(std::size(value)),
                                 IniPath().c_str());
        bigEndianPcm_ = _wcsicmp(value, L"little") != 0;
    }
    // Declared length of the WAV entity. Apple Music delivers PCM in real time,
    // so the byte count of the track is unknown when the response headers have
    // to be written; this is the ceiling the renderer is told. Too small
    // truncates the song, too large only leaves the progress bar short.
    {
        wchar_t value[16]{};
        GetPrivateProfileStringW(L"dlna", L"stream_seconds", L"600", value,
                                 static_cast<DWORD>(std::size(value)),
                                 IniPath().c_str());
        const int seconds = _wtoi(value);
        streamSeconds_ = static_cast<std::uint32_t>(
            std::min(std::max(seconds, 30), 7200));
    }
    // Prefer the real track length over the configured guess. The declared
    // entity length is what the renderer prints as the track duration, so a
    // guess is either too short (truncates the song) or too long (progress bar
    // never reaches the end). SMTC knows the real value; the watcher process
    // caches it and this read never blocks the audio path.
    if (!params.streamSeconds) TrackMonitor::Instance().EnsureStarted();
    if (!params.dlna.avTransportControl.empty() || !params.dlna.openHomePlaylist.empty() ||
        !params.dlna.location.empty()) {
        params_ = params;
        target_ = params.dlna;
    } else {
        return ammod::audio::kDlnaDeviceUnavailable;
    }
    // Up to ten seconds: network jitter absorbs better, at the cost of start /
    // seek latency. The ring itself is capped at 32 MB, which covers 192 kHz.
    bufferMs_ = std::min<std::uint32_t>(std::max<std::uint32_t>(params.streamBufferMs, 300u), 10000u);
    {
        // Ring capacity is decoupled from the pull buffer. A larger ring lets
        // the producer keep running when the renderer pauses for a moment
        // (Wi-Fi drop, its own decoding hiccup) instead of blocking the PCM
        // queue and back-pressuring Apple Music.
        wchar_t value[16]{};
        GetPrivateProfileStringW(L"dlna", L"ring_seconds", L"8", value,
                                 static_cast<DWORD>(std::size(value)),
                                 IniPath().c_str());
        const auto seconds = static_cast<std::uint32_t>(
            std::min(std::max(_wtoi(value), 3), 30));
        ringSeconds_ = std::max(seconds, bufferMs_ / 1000u + 3u);
    }
    // Wire shape: wav (default, unchanged), flac-file or live (close-delimited
    // FLAC). Read here so a change takes effect on the next track without
    // restarting Apple Music. params.streamShape wins when the caller sets it
    // explicitly (the self test does); otherwise the persisted ini decides,
    // which is the production path since the broker does not carry the shape
    // over IPC. A leftover "songcast" value from the removed experimental
    // mode is treated as wav instead of failing silently.
    shape_ = params.streamShape;
    if (shape_ == DlnaStreamShape::WavFile) {
        wchar_t value[16]{};
        GetPrivateProfileStringW(L"dlna", L"stream_format", L"wav", value,
                                 static_cast<DWORD>(std::size(value)),
                                 IniPath().c_str());
        shape_ = DlnaStreamShapeFromText(value);
    }
    std::wstring error;
    // A renderer that is booting, waking, or momentarily busy can fail the
    // first description fetch. Retry briefly instead of giving up silently,
    // and log every failure: an unlogged Open failure presents to the user as
    // "no sound at all" with nothing in the DLNA log to explain it.
    bool described = false;
    for (int attempt = 0; attempt < 2 && !described; ++attempt) {
        if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(400));
        described = control_.LoadDescription(target_, error);
        if (!described) {
            DlnaLog(L"open LoadDescription failed attempt=" + std::to_wstring(attempt) +
                    L" device=" + target_.friendlyName + L" location=" + target_.location +
                    L" reason=" + error);
        }
    }
    if (!described && !target_.udn.empty()) {
        // The UDN is the only stable identity. Renderers of the AURALiC /
        // LightningPlayer class re-bind their UPnP HTTP port every few minutes,
        // so the location cached in am-exclusive.ini is frequently stale while
        // nothing else about the device changed. Re-resolve it from a live
        // M-SEARCH instead of retrying an address that no longer listens, then
        // retry the description fetch against the current URL.
        std::wstring resolved;
        if (ResolveLocationByUdn(target_.udn, 1500, resolved) &&
            _wcsicmp(resolved.c_str(), target_.location.c_str()) != 0) {
            DlnaLog(L"open re-resolved device=" + target_.friendlyName +
                    L" stale=" + target_.location + L" current=" + resolved);
            target_.location = resolved;
            for (int attempt = 0; attempt < 2 && !described; ++attempt) {
                if (attempt) std::this_thread::sleep_for(std::chrono::milliseconds(300));
                described = control_.LoadDescription(target_, error);
                if (!described) {
                    DlnaLog(L"open LoadDescription failed after re-resolve attempt=" +
                            std::to_wstring(attempt) + L" location=" + target_.location +
                            L" reason=" + error);
                }
            }
        } else {
            DlnaLog(L"open re-resolve found no new location for udn=" + target_.udn);
        }
    }
    if (!described) {
        return ammod::audio::kDlnaDeviceUnavailable;
    }
    std::wstring sinkProtocolInfo;
    if (!target_.connectionManager.empty() &&
        !control_.GetSinkProtocolInfo(target_, sinkProtocolInfo, error)) {
        // Non-fatal: an unreadable Sink just means we cannot confirm the
        // renderer's formats, so fall back to the sinkUnknown candidate set
        // rather than refusing to play at all.
        DlnaLog(L"open GetSinkProtocolInfo failed (continuing sinkUnknown) device=" +
                target_.friendlyName + L" reason=" + error);
        sinkProtocolInfo.clear();
    }
    sinkProtocolInfoText_ = sinkProtocolInfo;
    // Run discovery while the helper starts. Explicit synthetic streams
    // have no system media session and never need to wait for one.
    if (params.streamSeconds) streamSeconds_ = params.streamSeconds;
    else RefreshTrackDurationFromSmtc(std::wstring());
    streamStartPositionMs_ = 0;
    if (seekRestart_) {
        const auto fullMs = trackDurationMsExact_ ? trackDurationMsExact_ : streamSeconds_ * 1000u;
        const auto position = params.streamSeconds ? DlnaPlaybackPosition{} : CurrentDlnaPlaybackPosition();
        const auto offset = position.valid && position.stampTick >= params.seekCommitTick
            ? position.positionMs : params.initialPositionMs;
        // An end-of-item or stale timestamp cannot describe the pending PCM.
        if (offset < fullMs) streamStartPositionMs_ = offset;
        DlnaLog(L"seek restart absolutePositionMs=" + std::to_wstring(streamStartPositionMs_) +
                L" durationMs=" + std::to_wstring(fullMs));
    }
    if (!BuildFormatCandidates(sinkProtocolInfo)) {
        DlnaLog(L"open failed: no supported format device=" + target_.friendlyName +
                L" sourceRate=" + std::to_wstring(params_.format.sampleRate) +
                L" sourceBits=" + std::to_wstring(EffectiveSourceValidBits(params_.format)));
        return ammod::audio::kDlnaFormatUnsupported;
    }
    if (!SetupStream()) {
        DlnaLog(L"open failed: stream server unavailable device=" + target_.friendlyName);
        return ammod::audio::kDlnaStreamFailed;
    }
    DlnaLog(L"open device=" + target_.friendlyName + L" openHome=" +
            std::to_wstring(target_.openHome) + L" avTransport=" +
            std::to_wstring(target_.avTransport) + L" rate=" +
            std::to_wstring(format_.sampleRate) + L" bits=" +
            std::to_wstring(format_.validBits) + L" wav=" + std::to_wstring(wav_) +
            L" converted=" + std::to_wstring(converted_) + L" url=" + streamUrl_);
    hasVolumeSupport_.store(target_.volume, std::memory_order_release);
    if (hasVolumeSupport_.load(std::memory_order_acquire)) {
        volumeWorkerStop_.store(false, std::memory_order_release);
        volumeDirty_.store(false, std::memory_order_release);
        muteDirty_.store(false, std::memory_order_release);
        if (!volumeWorker_.joinable()) {
            volumeWorker_ = std::thread(&DlnaSink::VolumeWorkerMain, this);
        }
    }
    lastError_.store(S_OK, std::memory_order_release);
    state_.store(AudioSinkState::Open, std::memory_order_release);
    return S_OK;
}

std::wstring DlnaSink::BuildStreamDidl() const {
    upnp::ItemMetadata fields;
    fields.artist = trackMetadata_.artist;
    fields.album = trackMetadata_.album;
    fields.trackNumber = trackMetadata_.trackNumber;
    fields.albumArtUri = artworkUrl_;
    const bool broadcast = shape_ == DlnaStreamShape::FlacLive;
    return upnp::BuildDidlLite(L"ame-" + GuidToken(),
        trackMetadata_.title.empty() ? L"Apple Music" : trackMetadata_.title,
        streamUrl_, protocolInfo_,
        broadcast ? std::wstring() : DlnaControlClient::TimeText(streamSeconds_) + L".000",
        broadcast, DlnaStreamShapeIsFile(shape_) ? totalBytes_ : 0,
        format_.sampleRate, format_.containerBits, format_.channels, fields);
}

bool DlnaSink::SendStreamToDevice() noexcept {
    std::wstring error;
    // File shapes are served as a musicTrack with duration and size: the shape
    // every renderer understands for a normal file, and the only one that
    // AURALiC-class devices accept from a live source. The close-delimited
    // live shape is an unbounded broadcast: audioBroadcast carries no duration
    // and no size, and the connection close is the end-of-item signal.
    const auto didl = BuildStreamDidl();
    if (target_.openHome && !target_.openHomePlaylist.empty()) {
        if (!target_.openHomeProduct.empty()) {
            std::uint32_t currentSource = 0;
            std::wstring sourceError;
            if (control_.OpenHomeProductSourceIndex(target_, currentSource, sourceError)) {
                if (currentSource != 0) {
                    DlnaLog(L"openhome switching Product SourceIndex from " +
                            std::to_wstring(currentSource) + L" to 0 (Playlist)");
                    control_.OpenHomeProductSetSourceIndex(target_, 0, sourceError);
                }
            } else {
                control_.OpenHomeProductSetSourceIndex(target_, 0, sourceError);
            }
        }
        // Verified against foo_upnp (BubbleUPnPServer 0.9-update51) on the LAN:
        // OpenHome Playlist has no SetStreams action. The sequence that actually
        // makes the renderer fetch our URL is
        //   Transport.Stop -> Playlist.DeleteAll ->
        //   Playlist.Insert(AfterId=0, Uri, Metadata) -> Playlist.Play.
        // Metadata MUST be non-empty DIDL-Lite: with empty metadata Insert still
        // succeeds, but Play then fails with UPnP 501 "null or empty input
        // string" and the device never issues a GET.
        if (!target_.openHomeTransport.empty()) {
            std::wstring stopError;
            if (!RetryOpenHomeLock([&](std::wstring& reason) {
                    return control_.OpenHomeStop(target_, reason);
                }, stopError, L"Transport.Stop")) {
                DlnaLog(L"openhome Transport.Stop failed device=" +
                        target_.friendlyName + L" reason=" + stopError);
                if (OpenHomeBusy(stopError)) {
                    controlFailures_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
            }
        }
        if (!RetryOpenHomeLock([&](std::wstring& reason) {
                return control_.OpenHomeDeleteAll(target_, reason);
            }, error, L"DeleteAll") && !error.starts_with(L"UPnP error 401:")) {
            DlnaLog(L"openhome DeleteAll failed, aborting playlist reset device=" +
                    target_.friendlyName + L" reason=" + error);
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::uint32_t newId = 0;
        if (RetryOpenHomeLock([&](std::wstring& reason) {
                return control_.OpenHomeInsert(target_, 0, streamUrl_, didl, newId, reason);
            }, error, L"Insert")) {
            DlnaLog(L"openhome Insert ok device=" + target_.friendlyName +
                    L" id=" + std::to_wstring(newId) +
                    L" metadataBytes=" + std::to_wstring(didl.size()));
            lastOpenHomeId_ = newId;
            error.clear();
            const auto playBegin = GetTickCount64();
            if (RetryOpenHomeLock([&](std::wstring& reason) {
                    return control_.OpenHomePlaylistPlay(target_, reason);
                }, error, L"Playlist.Play")) {
                DlnaLog(L"openhome DeleteAll+Insert+Playlist.Play sent device=" +
                        target_.friendlyName + L" playReplyMs=" +
                        std::to_wstring(GetTickCount64() - playBegin));
                return true;
            }
            DlnaLog(L"openhome Playlist.Play failed device=" + target_.friendlyName +
                    L" reason=" + error);
            if (OpenHomeBusy(error)) {
                std::wstring state, queryError;
                std::uint32_t current{};
                if (session_->BytesServed() && control_.OpenHomePlaylistId(target_, current, queryError) &&
                    current == newId && control_.OpenHomePlaylistTransportState(target_, state, queryError) &&
                    _wcsicmp(state.c_str(), L"Playing") == 0) return true;
                controlFailures_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            if (!target_.openHomeTransport.empty()) {
                std::wstring transportError;
                if (control_.OpenHomePlay(target_, transportError)) {
                    DlnaLog(L"openhome Insert + Transport.Play sent device=" +
                            target_.friendlyName);
                    return true;
                }
                DlnaLog(L"openhome Transport.Play failed device=" +
                        target_.friendlyName + L" reason=" + transportError);
            }
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Legacy OpenHome (v0 draft) has no Insert; hifi-relay drives those
        // devices with Playlist.Write(Id, Uris, Titles) + Playlist.Play(Id).
        // This is a compatibility fallback only - do not use it when Insert works.
        DlnaLog(L"openhome Insert failed device=" + target_.friendlyName + L" reason=" + error);
        if (!error.starts_with(L"UPnP error 401:")) {
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // The legacy path has no playlist ids to queue behind; auto-advance
        // will take the full-send fallback for this device.
        lastOpenHomeId_ = 0;
        std::wstring writeError;
        if (!control_.OpenHomeWrite(target_, 0, streamUrl_,
                trackMetadata_.title.empty() ? L"Apple Music" : trackMetadata_.title, writeError)) {
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
            DlnaLog(L"openhome legacy Write failed device=" + target_.friendlyName +
                    L" reason=" + writeError);
            return false;
        }
        error.clear();
        if (!control_.OpenHomePlaylistPlayId(target_, 0, error)) {
            error.clear();
            if (!control_.OpenHomePlaylistPlay(target_, error) &&
                (target_.openHomeTransport.empty() || !control_.OpenHomePlay(target_, error))) {
                controlFailures_.fetch_add(1, std::memory_order_relaxed);
                DlnaLog(L"openhome legacy Write + Play failed device=" +
                        target_.friendlyName + L" reason=" + error);
                return false;
            }
        }
        DlnaLog(L"openhome legacy Write+Playlist.Play sent device=" +
                target_.friendlyName);
        return true;
    }
    if (target_.avTransportControl.empty()) {
        DlnaLog(L"send failed: no AVTransport and no OpenHome Playlist device=" +
                target_.friendlyName);
        return false;
    }
    if (!control_.SetAvTransportUri(target_, streamUrl_, didl, error)) {
        controlFailures_.fetch_add(1, std::memory_order_relaxed);
        DlnaLog(L"SetAVTransportURI failed device=" + target_.friendlyName +
                L" reason=" + error);
        return false;
    }
    if (!control_.Play(target_, error)) {
        controlFailures_.fetch_add(1, std::memory_order_relaxed);
        DlnaLog(L"AVTransport Play failed device=" + target_.friendlyName +
                L" reason=" + error);
        return false;
    }
    DlnaLog(L"SetAVTransportURI + Play sent device=" + target_.friendlyName);
    return true;
}

HRESULT DlnaSink::Start(IIntegerPcmSource& source) noexcept {
    if (!session_ ||
        state_.load(std::memory_order_acquire) == AudioSinkState::Closed ||
        state_.load(std::memory_order_acquire) == AudioSinkState::Faulted) {
        return E_UNEXPECTED;
    }
    if (state_.load(std::memory_order_acquire) == AudioSinkState::Running) return S_OK;
    if (startedOnce_.load(std::memory_order_acquire)) {
        if (session_) session_->ResetAppendCancel();
        producerPaused_.store(false, std::memory_order_release);
        if (!producer_.joinable()) {
            producerStop_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(producerExitMutex_);
                producerExited_ = false;
            }
            producer_ = std::thread(&DlnaSink::ProducerMain, this);
        }
        std::wstring error;
        bool resumed = true;
        if (!target_.avTransportControl.empty()) {
            resumed = control_.Play(target_, error);
        } else if (!target_.openHomeTransport.empty()) {
            resumed = control_.OpenHomePlay(target_, error);
        }
        if (!resumed) {
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
            DlnaLog(L"resume play failed device=" + target_.friendlyName +
                    L" reason=" + error);
            RecordError(ammod::audio::kDlnaControlFailed);
            return ammod::audio::kDlnaControlFailed;
        }
        state_.store(AudioSinkState::Running, std::memory_order_release);
        return S_OK;
    }

    source_ = &source;
    bool started = false;
    for (std::size_t attempt = 0; attempt < formatCandidates_.size(); ++attempt) {
        producerStop_.store(false, std::memory_order_release);
        producerPaused_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(producerExitMutex_);
            producerExited_ = false;
        }
        producer_ = std::thread(&DlnaSink::ProducerMain, this);
        // Match the capture gate. A short file prefill lets the renderer
        // probe while the rest of the configured reserve is still arriving.
        const auto prefillMs = DlnaStreamShapeIsFile(shape_) ? DlnaStartupMs(bufferMs_) : bufferMs_;
        const auto targetBytes = static_cast<std::size_t>(
            static_cast<std::uint64_t>(format_.sampleRate) *
            static_cast<std::uint64_t>(format_.channels) *
            (format_.containerBits / 8u) * prefillMs / 1000u);
        const auto prefillBegin = GetTickCount64();
        const auto deadline = prefillBegin + (prefillMs <= 200u ? 500u : 3000u);
        while (session_ && session_->BufferedBytes() <
                   std::min<std::size_t>(targetBytes, session_->CapacityBytes() / 2u) &&
               !session_->EndOfStream() && GetTickCount64() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const std::uint32_t prevRate = s_lastDlnaSampleRate.exchange(format_.sampleRate);
        const bool crossFamily = (prevRate > 0 && IsDifferentClockFamily(prevRate, format_.sampleRate));
        if (crossFamily && resyncDelayMs_ > 0) {
            DlnaLog(L"cross clock-family transition: " + std::to_wstring(prevRate) +
                    L" -> " + std::to_wstring(format_.sampleRate) + L" applying resync delay ms=" +
                    std::to_wstring(resyncDelayMs_));
            std::this_thread::sleep_for(std::chrono::milliseconds(resyncDelayMs_));
        }
        const auto sendBegin = GetTickCount64();
        DlnaLog(L"start attempt=" + std::to_wstring(attempt) +
                L" prefillTargetMs=" + std::to_wstring(prefillMs) +
                L" beforeSendMs=" + std::to_wstring(sendBegin - prefillBegin) + L" rate=" +
                std::to_wstring(format_.sampleRate) + L" bits=" +
                std::to_wstring(format_.validBits) + L" wav=" + std::to_wstring(wav_));
        const bool queued = !attempt && params_.openHomeAfterId && target_.openHome &&
            !target_.openHomePlaylist.empty() && DlnaStreamShapeIsFile(shape_);
        if (queued) lastOpenHomeId_ = params_.openHomeAfterId;
        preparingPlay_.store(!queued, std::memory_order_release);
        const bool sent = queued ? AppendNextTrackToDevice() : SendStreamToDevice();
        preparingPlay_.store(false, std::memory_order_release);
        if (params_.dlnaStartupClock) params_.dlnaStartupClock->Request(false);
        if (sent && (queued || WaitForFirstGet(4000))) {
            DlnaLog(std::wstring(queued ? L"successor queued url=" : L"device started pulling url=") + streamUrl_ +
                    L" controlAndGetMs=" + std::to_wstring(GetTickCount64() - sendBegin));
            started = true;
            break;
        }
        DlnaLog(L"attempt failed or device did not GET url=" + streamUrl_);
        // The device rejected the URI or never fetched it. Retire this stream
        // and probe the next lower rate/depth candidate.
        producerStop_.store(true, std::memory_order_release);
        if (session_) session_->Abort();
        JoinProducer();
        if (!sent && target_.openHome) break;
        std::wstring stopError;
        if (!target_.avTransportControl.empty()) {
            (void)control_.Stop(target_, stopError);
        } else if (!target_.openHomeTransport.empty()) {
            (void)control_.OpenHomeStop(target_, stopError);
        }
        if (attempt + 1 >= formatCandidates_.size()) break;
        if (!TryNextFormat()) break;
    }
    if (!started) {
        RecordError(ammod::audio::kDlnaControlFailed);
        return ammod::audio::kDlnaControlFailed;
    }
    // A short item can already be sealed before a slow Play response.
    startedOnce_.store(true, std::memory_order_release);
    state_.store(AudioSinkState::Running, std::memory_order_release);
    return S_OK;
}

void DlnaSink::UpdateAndroidClock() noexcept {
    auto* clock = params_.dlnaStartupClock;
    if (!clock || !session_ || recoveryDone_ || producerPaused_.load(std::memory_order_acquire)) return;
    if (preparingPlay_.load(std::memory_order_acquire)) session_->CheckAndroidPreroll();
    if ((preparingPlay_.load(std::memory_order_acquire) || queuedFile_) &&
        session_->NeedsStartupPcm() && !clock->queueHigh.load(std::memory_order_acquire)) {
        clock->Request(true);
        return;
    }
    // A phone that waited for five seconds of media can now consume its
    // reserve at the normal DAC rate. Slow only the source callback schedule,
    // never the encoded samples. Bound this to the first 20 s of a real GET.
    const auto ready = session_->AndroidReadyTick();
    if (!ready || preparingPlay_.load(std::memory_order_acquire)) return;
    const auto now = GetTickCount64();
    const auto elapsed = now > ready ? now - ready : 0;
    const auto sent = session_->AndroidSentMs();
    const auto lead = sent > elapsed ? sent - elapsed : 0;
    if (elapsed >= 20000 || lead <= 2500 || session_->UnsentFrames() > format_.sampleRate / 2) {
        recoveryDone_ = true;
        clock->Recover(false);
        DlnaLog(L"android pacing finished estimatedLeadMs=" + std::to_wstring(lead));
    } else {
        if (!recoveryStarted_) {
            recoveryStarted_ = true;
            DlnaLog(L"android pacing begin estimatedLeadMs=" + std::to_wstring(lead));
        }
        clock->Recover(true);
    }
}

void DlnaSink::ProducerMain() noexcept {
    // This thread drains the SPSC queue that the real-time P0 callback writes
    // into. At normal priority a CPU-hungry neighbour can starve it long
    // enough for the queue to back up, at which point P0 pushes fail and audio
    // is dropped even though the network is fine. Above-normal keeps the drain
    // responsive without competing with MMCSS audio threads.
    const int previousPriority = GetThreadPriority(GetCurrentThread());
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // The sample buffer is sized in int32 slots: one slot per channel per
    // frame. Hard-coding 2 here silently corrupts mono sources (Fill writes
    // half the buffer, PackChunk then reads the uninitialised tail as noise)
    // and overflows anything above stereo.
    const std::uint32_t channels = std::max<std::uint32_t>(1u, format_.channels);
    const auto samplesPerChunk = static_cast<std::size_t>(chunkFrames_) * channels;
    std::vector<std::int32_t> samples(samplesPerChunk);
    std::vector<BYTE> packed;
    for (;;) {
        // Prune retired sessions whose grace period has passed.
        if (!retiredSessions_.empty()) {
            const auto now = GetTickCount64();
            for (auto it = retiredSessions_.begin(); it != retiredSessions_.end();) {
                if (now >= it->second && retiredSessions_.size() > 2) {
                    if (it->first) server_.RemoveSession(it->first->Token());
                    it = retiredSessions_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (producerStop_.load(std::memory_order_acquire)) break;
        UpdateAndroidClock();
        if (producerPaused_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (shortPredecessor_) CheckShortPredecessor();
        // Gentle-queue watchdog: a renderer that does not auto-continue into
        // the queued track would sit silent forever. Escalate to an explicit
        // Play when nobody has come to read the queued session in time.
        if (pendingPlayDeadlineTick_ != 0 &&
            GetTickCount64() >= pendingPlayDeadlineTick_) {
            if (session_ && session_->ReadersCreated() == 0) {
                bool isPlaying = false;
                if (target_.openHome && !target_.openHomePlaylist.empty()) {
                    std::wstring state;
                    std::wstring err;
                    if (control_.OpenHomePlaylistTransportState(target_, state, err)) {
                        isPlaying = _wcsicmp(state.c_str(), L"Stopped") != 0;
                    } else isPlaying = true; // no evidence that the previous tail ended
                } else if (!target_.avTransportControl.empty()) {
                    std::wstring state;
                    std::wstring err;
                    if (control_.GetTransportState(target_, state, err)) {
                        if (state == L"PLAYING" || state == L"TRANSITIONING") {
                            isPlaying = true;
                        }
                    }
                }
                if (isPlaying || session_->ReadersCreated() != 0 ||
                    producerStop_.load(std::memory_order_acquire)) {
                    // Renderer is still actively playing the previous track!
                    // Leave playback alone and recheck in one second.
                    pendingPlayDeadlineTick_ = GetTickCount64() + 1000;
                } else {
                    pendingPlayDeadlineTick_ = 0;
                    DlnaLog(L"auto-advance: renderer did not pull the queued track, "
                            L"forcing play");
                    std::wstring error;
                    bool forced = false;
                    if (!target_.openHome) {
                        forced = control_.Play(target_, error);
                    } else if (lastOpenHomeId_ == 0) {
                        forced = SendStreamToDevice();
                    } else {
                        forced = control_.OpenHomePlaylistPlayId(target_, lastOpenHomeId_,
                                                                 error);
                        if (!forced) {
                            error.clear();
                            forced = control_.OpenHomePlaylistPlay(target_, error);
                        }
                    }
                    if (!forced) {
                        controlFailures_.fetch_add(1, std::memory_order_relaxed);
                        DlnaLog(L"auto-advance force play failed device=" +
                                target_.friendlyName + L" reason=" + error);
                    }
                }
            } else {
                pendingPlayDeadlineTick_ = 0;
            }
        }
        if (!source_) break;
        const HRESULT prepared = source_->Prepare(chunkFrames_);
        if (prepared == kAudioSourceWouldBlock) {
            waitingForSource_.store(true, std::memory_order_release);
            if (params_.sourceReadyEvent) {
                WaitForSingleObject(params_.sourceReadyEvent, 20);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            continue;
        }
        if (prepared == S_FALSE) {
            waitingForSource_.store(false, std::memory_order_release);
            // This is a real source EOF, not AdvanceToNextTrack's metadata-
            // driven live switch. The v6 helper retains the clean FlacLive EOS
            // and adds only a diagnostic delay after the FLAC tail.
            SubmitNaturalEndOfStreamDelayed();
            break;
        }
        if (FAILED(prepared)) {
            RecordError(prepared);
            break;
        }
        std::uint32_t written = 0;
        bool eos = false;
        const HRESULT filled = source_->Fill(samples.data(), chunkFrames_, written, eos);
        if (FAILED(filled)) {
            RecordError(filled);
            break;
        }
        if (written == 0 && !eos) {
            waitingForSource_.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        waitingForSource_.store(false, std::memory_order_release);
        if (awaitingDuration_ && startedOnce_.load(std::memory_order_acquire)) TryLateDuration();
        // Append the chunk, rolling over to the next track's session when the
        // declared entity is exhausted. A chunk can straddle the boundary:
        // frames past it already belong to the next track (Apple Music feeds
        // gapless PCM through the same converter) and are appended after the
        // rollover, so nothing is dropped or duplicated.
        std::size_t offsetFrames = 0;
        bool failed = false;
        while (offsetFrames < written) {
            const bool trackBoundaryReached =
                (trackFramesExact_ != 0 && sessionFramesProduced_ >= trackFramesExact_) ||
                (trackFramesExact_ == 0 && externalTrackBoundaryPending_.load(std::memory_order_acquire));
            if (trackBoundaryReached) {
                // A very short seek suffix can finish while the original Play
                // is still in flight. Seal it before waiting for playlist ownership.
                if (!startedOnce_.load(std::memory_order_acquire) && DlnaStreamShapeIsFile(shape_)) {
                    FlushEncoderTail();
                    session_->Append(nullptr, 0, true);
                    while (!startedOnce_.load(std::memory_order_acquire) &&
                           !producerStop_.load(std::memory_order_acquire)) Sleep(5);
                    if (producerStop_.load(std::memory_order_acquire)) break;
                }
                externalTrackBoundaryPending_.store(false, std::memory_order_release);
                if (!AdvanceToNextTrack()) {
                    RecordError(ammod::audio::kDlnaStreamFailed);
                    failed = true;
                    break;
                }
            }
            std::uint32_t allowed = static_cast<std::uint32_t>(written - offsetFrames);
            if (trackFramesExact_ != 0) {
                const auto remainingFrames = trackFramesExact_ - sessionFramesProduced_;
                allowed = static_cast<std::uint32_t>(std::min<std::uint64_t>(
                    allowed, remainingFrames));
            }
            if (allowed == 0) continue;
            if (!PackChunk(samples.data() + offsetFrames * channels, allowed,
                           false, packed)) {
                RecordError(E_FAIL);
                failed = true;
                break;
            }
            if (!session_->Append(packed.data(), packed.size(), false)) {
                RecordError(ammod::audio::kDlnaStreamFailed);
                failed = true;
                break;
            }
            sessionFramesProduced_ += allowed;
            submittedFrames_.fetch_add(allowed, std::memory_order_relaxed);
            offsetFrames += allowed;
        }
        if (failed) break;
        if (eos) {
            // Fill-reported EOS is the same terminal path as S_FALSE above.
            SubmitNaturalEndOfStreamDelayed();
            break;
        }
    }
    waitingForSource_.store(false, std::memory_order_release);
    if (previousPriority != THREAD_PRIORITY_ERROR_RETURN) {
        (void)SetThreadPriority(GetCurrentThread(), previousPriority);
    }
    {
        std::lock_guard<std::mutex> lock(producerExitMutex_);
        producerExited_ = true;
    }
    producerExitCv_.notify_all();
}

bool DlnaSink::PackChunk(const std::int32_t* samples, std::uint32_t frames,
                         bool endOfStream, std::vector<BYTE>& output) noexcept {
    if (DlnaStreamShapeUsesFlac(shape_)) {
        // FLAC frames are emitted whole, so the encoder buffers up to one block
        // and hands back whatever is ready. Nothing is produced for a partial
        // block, which is why Drain may return an empty vector. The live shape
        // shares this path: it is a real FLAC stream, just without a declared
        // total.
        output.clear();
        if (samples && frames != 0) flac_.Push(samples, frames);
        if (endOfStream) {
            flac_.Finish(output);
        } else {
            flac_.Drain(output);
        }
        return true;
    }
    (void)endOfStream;
    if (!samples || frames == 0) return true;
    // See ProducerMain: the channel count must come from the negotiated format,
    // not a stereo assumption, or mono/multichannel sources pack garbage.
    const std::uint32_t channels = std::max<std::uint32_t>(1u, format_.channels);
    const std::size_t sampleCount = static_cast<std::size_t>(frames) * channels;
    const std::uint32_t bytesPerSample = format_.containerBits / 8u;
    output.resize(sampleCount * bytesPerSample);
    // Bare LPCM (audio/L16, audio/L24) is defined by RFC 3551/3190 as
    // big-endian. WAV is always little-endian. Emitting canonical
    // little-endian bytes for a bare LPCM stream makes every sample byte-
    // swapped, which the renderer decodes as full-scale noise.
    const std::uint16_t bits = static_cast<std::uint16_t>(format_.containerBits);
    if (!wav_ && bigEndianPcm_) {
        return PackLpcmNetworkOrder(samples, output.data(), sampleCount, bits);
    }
    return PackCanonicalPcm32(samples, output.data(), sampleCount, bits);
}

void DlnaSink::FlushEncoderTail() noexcept {
    if (!DlnaStreamShapeUsesFlac(shape_) || !session_) return;
    std::vector<BYTE> tail;
    if (!PackChunk(nullptr, 0, true, tail) || tail.empty()) return;
    (void)session_->Append(tail.data(), tail.size(), false);
}

void DlnaSink::SubmitNaturalEndOfStreamDelayed() noexcept {
    if (!session_) return;
    if (shape_ == DlnaStreamShape::FlacFile && trackFramesExact_ != 0 &&
        sessionFramesProduced_ < trackFramesExact_) {
        const auto missingFrames = trackFramesExact_ - sessionFramesProduced_;
        if (missingFrames > 0 && missingFrames <= static_cast<std::uint64_t>(format_.sampleRate) * 30ull) {
            DlnaLog(L"padding natural EOS tail silence frames=" + std::to_wstring(missingFrames) +
                    L" produced=" + std::to_wstring(sessionFramesProduced_) +
                    L" exact=" + std::to_wstring(trackFramesExact_));
            std::vector<std::int32_t> silence(chunkFrames_ * format_.channels, 0);
            std::uint64_t padLeft = missingFrames;
            std::vector<BYTE> padPacked;
            while (padLeft > 0 && !producerStop_.load(std::memory_order_acquire)) {
                const auto cur = static_cast<std::uint32_t>(std::min<std::uint64_t>(padLeft, chunkFrames_));
                if (!PackChunk(silence.data(), cur, false, padPacked)) break;
                if (!session_->Append(padPacked.data(), padPacked.size(), false)) break;
                sessionFramesProduced_ += cur;
                padLeft -= cur;
            }
        }
    }
    FlushEncoderTail();
    const bool live = shape_ == DlnaStreamShape::FlacLive;
    // File shapes (wav / flac-file) are sealed BEFORE the wait. Declaring the
    // terminal block is what tells the renderer the entity ends here; it can
    // then play out the buffer it already holds while we keep the session - and
    // its TCP connection - alive. live must not seal early: a close-delimited
    // stream that ends is exactly what makes the renderer stop, so it is sealed
    // only after the wait.
    //
    // Before this change the wait existed only on the live path, so wav and
    // flac-file submitted EOS and let the runtime retire immediately: the
    // renderer lost whatever its own buffer still held.
    if (!live) {
        (void)session_->Append(nullptr, 0, true);
        endOfStreamSubmitted_.store(true, std::memory_order_release);
        endOfStreamTick_.store(GetTickCount64(), std::memory_order_release);
    }
    if (!live && target_.openHome && lastOpenHomeId_ && session_->TotalBytes() >
            session_->BytesWritten() + session_->HeaderBytes()) {
        // A fallback declaration can outlive the real file. An empty sender
        // ring proves nothing about the phone's playout position. Use its
        // OpenHome clock when available before permitting destructive restart.
        const auto realMs = sessionFramesProduced_ * 1000ull / format_.sampleRate;
        std::uint64_t tailMs = 6500;
        std::uint32_t position{}, duration{};
        std::wstring error;
        if (!target_.openHomeTime.empty() && control_.OpenHomeTime(target_, position, duration, error)) {
            const auto played = static_cast<std::uint64_t>(position) * 1000u;
            if (played <= realMs) tailMs = std::min<std::uint64_t>(realMs - played + 250, 15000);
        }
        DlnaLog(L"short file, waiting for renderer tail ms=" + std::to_wstring(tailMs) +
                L" realMs=" + std::to_wstring(realMs) + L" deviceSeconds=" + std::to_wstring(position));
        incompleteTailUntil_.store(GetTickCount64() + tailMs, std::memory_order_release);
        return;
    }
    // All encoded audio, including the final partial FLAC block, has already
    // been appended before this wait. Keeping the HTTP session open lets the
    // renderer consume more of its internal tail buffer before it sees EOS. No
    // PCM is inserted, removed, delayed or resampled.
    // v8: as soon as a successor is pending, shorten only the wait and still
    // submit a natural EOS so the rebind can run. A manual stop still cancels
    // the wait outright - but only a real stop does: see Stop(), which now waits
    // for this hold instead of cancelling it on every runtime retirement.
    constexpr std::uint64_t kDiagnosticDelayMs = 35000;
    const auto beginTick = GetTickCount64();
    naturalEosHoldDeadlineTick_.store(beginTick + kDiagnosticDelayMs,
                                      std::memory_order_release);
    naturalEosHold_.store(true, std::memory_order_release);
    bool successorPending = naturalEosDelayCancel_.load(std::memory_order_acquire);
    if (successorPending) {
        DlnaLog(std::wstring(L"natural EOS hold skipped for pending successor live=") +
                (live ? L"1" : L"0"));
    } else {
        DlnaLog(std::wstring(L"natural EOS hold begin ms=35000 live=") +
                (live ? L"1" : L"0"));
    }
    const auto deadline = beginTick + kDiagnosticDelayMs;
    std::uint64_t emptySinceTick = 0;
    while (!successorPending && GetTickCount64() < deadline) {
        if (!live && session_->Delivered()) break;
        if (producerStop_.load(std::memory_order_acquire)) {
            DlnaLog(L"natural EOS hold cancelled by manual stop");
            naturalEosHold_.store(false, std::memory_order_release);
            return;
        }
        if (session_ && session_->BufferedBytes() == 0 && session_->EndOfStream()) {
            if (emptySinceTick == 0) {
                emptySinceTick = GetTickCount64();
            } else if (GetTickCount64() - emptySinceTick >= 3000) {
                DlnaLog(L"natural EOS hold finished early: buffer fully drained by renderer");
                break;
            }
        } else {
            emptySinceTick = 0;
        }
        Sleep(25);
        successorPending = naturalEosDelayCancel_.load(std::memory_order_acquire);
    }
    naturalEosHold_.store(false, std::memory_order_release);
    if (producerStop_.load(std::memory_order_acquire)) {
        DlnaLog(L"natural EOS hold cancelled by manual stop");
        return;
    }
    if (live) {
        (void)session_->Append(nullptr, 0, true);
        endOfStreamSubmitted_.store(true, std::memory_order_release);
        endOfStreamTick_.store(GetTickCount64(), std::memory_order_release);
    }
    const auto submittedTick = GetTickCount64();
    if (successorPending) {
        DlnaLog(L"natural EOS released early for successor after ms=" +
                std::to_wstring(submittedTick - beginTick));
    } else {
        DlnaLog(L"natural EOS hold finished after ms=" +
                std::to_wstring(submittedTick - beginTick));
    }
}

bool DlnaSink::JoinProducer(std::uint32_t gracefulMs) noexcept {
    if (!producer_.joinable()) return true;
    if (gracefulMs != 0) {
        std::unique_lock<std::mutex> lock(producerExitMutex_);
        if (!producerExitCv_.wait_for(lock,
                std::chrono::milliseconds(gracefulMs),
                [this] { return producerExited_; })) {
            return false;
        }
        producer_.join();
        return true;
    }
    producer_.join();
    return true;
}

void DlnaSink::Pause() noexcept {
    if (state_.load(std::memory_order_acquire) != AudioSinkState::Running) return;
    producerPaused_.store(true, std::memory_order_release);
    std::wstring error;
    if (!target_.avTransportControl.empty()) {
        if (!control_.Pause(target_, error)) {
            controlFailures_.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (!target_.openHomeTransport.empty() &&
               !control_.OpenHomePause(target_, error)) {
        controlFailures_.fetch_add(1, std::memory_order_relaxed);
    }
    state_.store(AudioSinkState::Open, std::memory_order_release);
}

void DlnaSink::Stop() noexcept {
    // Disable calls Stop, Close and then the destructor. Only the owner of
    // the producer may stop this track. Later calls could stop its successor
    // or repeat a network timeout against an offline phone.
    if (!producer_.joinable()) return;
    producerPaused_.store(false, std::memory_order_release);
    // A natural end may still be inside its hold. Cancelling that hold on a
    // runtime retirement is what cut the tail of every track: the retirement
    // fires as soon as Apple tears the graph down, which is exactly when the
    // renderer still has its own buffer left to play. Let the hold finish; a
    // pending successor releases it within one 25 ms tick, so this only waits
    // for as long as the wait itself would have run.
    // A retirement that lands while a natural end is in progress must behave
    // exactly like a natural end: no transport Stop and no Abort. Otherwise the
    // wait below delays this Stop by up to 8 s, the next track opens and plays
    // in the meantime, and this late Stop then lands on the NEW session and
    // silences the device (observed: transport STOPPED while the body was still
    // streaming at full rate).
    const bool cancelledBySuccessor = naturalEosDelayCancel_.load(std::memory_order_acquire);
    if (cancelledBySuccessor) {
        naturalEosHold_.store(false, std::memory_order_release);
    }
    const bool naturalEndInProgress =
        !cancelledBySuccessor && (naturalEosHold_.load(std::memory_order_acquire) != false);
    if (naturalEndInProgress) {
        const auto holdDeadline =
            naturalEosHoldDeadlineTick_.load(std::memory_order_acquire);
        // Never inherit the whole 35 s here: this runs on the runtime worker, and
        // blocking it for half a minute would also block the successor
        // registration that is supposed to release the hold. The renderer trails
        // playback by a few seconds, so a bounded wait is what the tail needs -
        // and a track change stays responsive.
        constexpr std::uint64_t kStopHoldWaitMs = 8000;
        const auto waitUntil = std::min<std::uint64_t>(
            holdDeadline, GetTickCount64() + kStopHoldWaitMs);
        while (naturalEosHold_.load(std::memory_order_acquire) &&
               !naturalEosDelayCancel_.load(std::memory_order_acquire) &&
               GetTickCount64() < waitUntil) {
            Sleep(25);
        }
    }
    producerStop_.store(true, std::memory_order_release);
    const bool naturalEos = CompletedOpenHomeId() != 0 || (!cancelledBySuccessor &&
                            (endOfStreamSubmitted_.load(std::memory_order_acquire) ||
                             naturalEndInProgress));
    // Wake a producer blocked in Append WITHOUT aborting the session first:
    // live connections must see the next playlist item rather than an RST.
    // If the producer still does not exit within a second, abort the session
    // (producer only honours aborted_ / appendCancelled_) and join again.
    const auto stoppingSession = publishedSession_.load(std::memory_order_acquire);
    if (stoppingSession) {
        if (shape_ != DlnaStreamShape::FlacLive) {
            // Never reset a connection that has already delivered its whole
            // entity: the renderer may still be collecting the tail, and an
            // Abort turns those reads into an empty 206 it gives up on - the
            // audible "cut just before the end".
            if (!naturalEos) stoppingSession->Abort();
        } else {
            stoppingSession->RequestAppendCancel();
        }
    }
    if (!JoinProducer(1000)) {
        if (auto current = publishedSession_.load(std::memory_order_acquire); current && !naturalEos)
            current->Abort();
        JoinProducer();
    }
    std::wstring error;
    if (naturalEos) {
        // The producer has already flushed the FLAC tail and sealed the live
        // session. Runtime retirement calls Stop/Close after native stop; an
        // additional OpenHome Stop here can discard audio still buffered by
        // the renderer. Let the renderer consume that tail and finish on EOS.
        // Manual stop/pause, track switches and format changes never set this
        // flag, so their transport-control behaviour remains unchanged.
        DlnaLog(L"natural EOS: transport stop suppressed");
    } else if (!target_.avTransportControl.empty()) {
        (void)control_.Stop(target_, error);
    } else if (!target_.openHomeTransport.empty()) {
        (void)control_.OpenHomeStop(target_, error);
    }
    waitingForSource_.store(false, std::memory_order_release);
    if (session_) {
        state_.store(AudioSinkState::Open, std::memory_order_release);
    } else {
        state_.store(AudioSinkState::Closed, std::memory_order_release);
    }
}

void DlnaSink::Close() noexcept {
    volumeWorkerStop_.store(true, std::memory_order_release);
    volumeCv_.notify_all();
    if (volumeWorker_.joinable()) {
        volumeWorker_.join();
    }
    Stop();
    // Prune retired sessions whose grace period has expired.
    const auto now = GetTickCount64();
    for (auto it = retiredSessions_.begin(); it != retiredSessions_.end();) {
        if (now >= it->second) {
            if (it->first) server_.RemoveSession(it->first->Token());
            it = retiredSessions_.erase(it);
        } else {
            ++it;
        }
    }
    CloseStream(); // retires current session without aborting
    startedOnce_.store(false, std::memory_order_release);
    endOfStreamSubmitted_.store(false, std::memory_order_release);
    endOfStreamTick_.store(0, std::memory_order_release);
    incompleteTailUntil_.store(0, std::memory_order_release);
    lastOpenHomeId_ = 0;
    pendingPlayDeadlineTick_ = 0;
    trackDurationMsExact_ = 0;
    lastTrackTitle_.clear();
    trackMetadata_ = {};
    previousMetadata_ = {};
    awaitingDuration_ = false;
    shortPredecessor_.reset();
    artworkUrl_.clear();
    if (shape_ != DlnaStreamShape::FlacLive) liveAlias_.clear();
    source_ = nullptr;
    state_.store(AudioSinkState::Closed, std::memory_order_release);
}

std::size_t DlnaSink::BufferedFrames() const noexcept {
    const auto current = publishedSession_.load(std::memory_order_acquire);
    if (!current || !current->Format().sampleRate) return 0;
    // The coordinator and software clock count source frames, even after SRC.
    return static_cast<std::size_t>(current->UnsentFrames() * params_.format.sampleRate /
                                    current->Format().sampleRate);
}

std::uint32_t DlnaSink::CompletedOpenHomeId() const noexcept {
    const auto current = publishedSession_.load(std::memory_order_acquire);
    if (!current || !current->EndOfStream() || !current->Delivered() || current->Aborted() ||
        !DlnaStreamShapeIsFile(current->Shape())) return 0;
    return lastOpenHomeId_.load(std::memory_order_acquire);
}

bool DlnaSink::EndOfStreamComplete() const noexcept {
    const auto current = publishedSession_.load(std::memory_order_acquire);
    if (!current) return true;
    // A fully delivered track can still be waiting for the next title on
    // this same graph. Only a true source EOS may let the runtime retire it.
    if (!EndOfStreamSubmitted()) return false;
    if (DlnaStreamShapeIsFile(current->Shape())) {
        // A probe can retain the ring after the playback GET completed. A
        // reader can also empty it before the last send() has succeeded.
        if (current->EndOfStream() && current->Delivered()) return true;
        if (current->EndOfStream() && !current->AllPayloadSent()) return false;
        if (current->EndOfStream() && target_.openHome && lastOpenHomeId_ &&
            current->TotalBytes() > current->BytesWritten() + current->HeaderBytes()) {
            const auto until = incompleteTailUntil_.load(std::memory_order_acquire);
            return until && GetTickCount64() >= until;
        }
    } else if (current->Finished()) return true;
    // The renderer may have stopped reading (it answered a stale resume Range
    // with a 416 and gave up), so a drained ring is not a precondition for
    // "this stream is over". After two seconds the runtime must be allowed to
    // close this sink and open the next format.
    const auto tick = endOfStreamTick_.load(std::memory_order_acquire);
    return tick != 0 && GetTickCount64() - tick > 2000;
}

AudioSinkStats DlnaSink::Stats() const noexcept {
    AudioSinkStats stats{};
    stats.kind = AudioSinkKind::Dlna;
    stats.state = state_.load(std::memory_order_acquire);
    stats.submittedFrames = submittedFrames_.load(std::memory_order_acquire);
    stats.underruns = underruns_.load(std::memory_order_acquire);
    stats.controlFailures = controlFailures_.load(std::memory_order_acquire);
    stats.lastError = lastError_.load(std::memory_order_acquire);
    // Sample the server's synchronized registry, including draining URLs.
    // The producer can be rotating its private retiredSessions_ concurrently.
    stats.bytesServed = server_.BytesServed();
    stats.bufferedFrames = BufferedFrames();
    return stats;
}

void DlnaSink::SetVolume(float volume) noexcept {
    if (!hasVolumeSupport_.load(std::memory_order_acquire)) return;
    const auto vol = static_cast<std::uint32_t>(
        std::clamp(std::round(volume * 100.0f), 0.0f, 100.0f));
    pendingVolume_.store(vol, std::memory_order_release);
    volumeDirty_.store(true, std::memory_order_release);
    volumeCv_.notify_one();
}

void DlnaSink::SetMute(bool mute) noexcept {
    if (!hasVolumeSupport_.load(std::memory_order_acquire)) return;
    pendingMute_.store(mute, std::memory_order_release);
    muteDirty_.store(true, std::memory_order_release);
    volumeCv_.notify_one();
}

void DlnaSink::VolumeWorkerMain() noexcept {
    constexpr auto kMinInterval = std::chrono::milliseconds(80);
    auto lastCallTime = std::chrono::steady_clock::now() - kMinInterval;

    while (!volumeWorkerStop_.load(std::memory_order_acquire)) {
        std::unique_lock lock(volumeMutex_);
        volumeCv_.wait(lock, [this] {
            return volumeWorkerStop_.load(std::memory_order_acquire) ||
                   volumeDirty_.load(std::memory_order_acquire) ||
                   muteDirty_.load(std::memory_order_acquire);
        });

        if (volumeWorkerStop_.load(std::memory_order_acquire)) break;

        const auto now = std::chrono::steady_clock::now();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastCallTime);
        if (elapsed < kMinInterval) {
            const auto waitTime = kMinInterval - elapsed;
            lock.unlock();
            std::this_thread::sleep_for(waitTime);
            continue;
        }

        if (muteDirty_.exchange(false, std::memory_order_acq_rel)) {
            const bool mute = pendingMute_.load(std::memory_order_acquire);
            lock.unlock();

            std::wstring error;
            if (!control_.SetMute(target_, mute, error)) {
                DlnaLog(L"DlnaSink: SetMute failed: " + error);
                if (error.find(L"501") != std::wstring::npos ||
                    error.find(L"606") != std::wstring::npos ||
                    error.find(L"701") != std::wstring::npos) {
                    hasVolumeSupport_.store(false, std::memory_order_release);
                    DlnaLog(L"DlnaSink: device reported fixed output mode; disabling hardware volume sync");
                }
            } else {
                DlnaLog(L"DlnaSink: SetMute(" + std::wstring(mute ? L"true" : L"false") + L") succeeded");
            }
            lastCallTime = std::chrono::steady_clock::now();
            continue;
        }

        if (volumeDirty_.exchange(false, std::memory_order_acq_rel)) {
            const std::uint32_t vol = pendingVolume_.load(std::memory_order_acquire);
            lock.unlock();

            std::wstring error;
            if (!control_.SetVolume(target_, vol, error)) {
                DlnaLog(L"DlnaSink: SetVolume(" + std::to_wstring(vol) + L") failed: " + error);
                if (error.find(L"501") != std::wstring::npos ||
                    error.find(L"606") != std::wstring::npos ||
                    error.find(L"701") != std::wstring::npos) {
                    hasVolumeSupport_.store(false, std::memory_order_release);
                    DlnaLog(L"DlnaSink: device reported fixed output mode; disabling hardware volume sync");
                }
            } else {
                DlnaLog(L"DlnaSink: SetVolume(" + std::to_wstring(vol) + L") succeeded");
            }
            lastCallTime = std::chrono::steady_clock::now();
            continue;
        }
    }
}

} // namespace ammod::audio_v2
