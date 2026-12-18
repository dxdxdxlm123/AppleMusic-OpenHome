#pragma once

#include "AudioSink.h"
#include "PcmTypes.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ammod::audio_v2 {

// A bounded byte ring fed by the sink producer and drained by one or more
// HTTP connections at the renderer's pull rate. Append may block the producer
// thread (never the Apple callback) when nobody is draining.
//
// Each connection owns an independent read cursor into the same ring. This is
// deliberate: renderers routinely open a probe connection and then a real
// playback connection (and sometimes keep both alive). Giving every connection
// its own cursor means a probe cannot steal audio from the connection that is
// actually playing, and neither one is terminated when the other appears.
class DlnaStreamSession final {
public:
    DlnaStreamSession(std::wstring token, PcmFormat format, DlnaStreamShape shape,
                      std::uint32_t capacityBytes, std::wstring contentFeatures,
                      std::uint64_t totalBytes, std::vector<BYTE> wavMetadata = {});
    ~DlnaStreamSession();

    DlnaStreamSession(const DlnaStreamSession&) = delete;
    DlnaStreamSession& operator=(const DlnaStreamSession&) = delete;

    const std::wstring& Token() const noexcept { return token_; }
    const PcmFormat& Format() const noexcept { return format_; }
    DlnaStreamShape Shape() const noexcept { return shape_; }
    // Content-Type actually written on the wire. Empty means "derive it from
    // the shape"; the sink overrides it when the renderer advertises a
    // different spelling (audio/x-wav instead of audio/wav).
    const std::wstring& Mime() const noexcept { return mime_; }
    void SetMime(std::wstring mime) noexcept { mime_ = std::move(mime); }
    // True when the body is a WAV container (file-shaped or unbounded). Both
    // FLAC shapes carry no RIFF header.
    bool Wav() const noexcept { return DlnaStreamShapeUsesWavContainer(shape_); }
    const std::wstring& ContentFeatures() const noexcept { return contentFeatures_; }

    // Constructor totalBytes uses the legacy 44 + PCM convention for WAV. An
    // accepted metadata chunk is added once; TotalBytes is the final immutable
    // entity size used by HTTP and DIDL. Malformed chunks are ignored.
    std::uint64_t TotalBytes() const noexcept { return totalBytes_; }
    // Configured before the URL is published. A short metadata probe never
    // enables decoder read-ahead. Only the Android playback GET does.
    void EnableAndroidStartup(std::uint64_t frames, std::uint64_t earliestStart,
                              std::uint32_t startupWindowMs) noexcept {
        androidStartup_ = true;
        androidEarliestStart_ = earliestStart;
        androidStartupWindowMs_ = startupWindowMs;
        if (frames && totalBytes_ > HeaderBytes()) {
            // Include verbatim FLAC framing overhead. Pacing raw PCM byte
            // counts alone adds seconds of unsent data on long tracks.
            androidByteRate_ = ((totalBytes_ - HeaderBytes()) * format_.sampleRate + frames - 1) / frames;
        }
    }
    std::uint64_t AndroidByteRate() const noexcept { return androidByteRate_; }
    std::uint32_t AndroidStartupWindowMs() const noexcept {
        return androidStartupWindowMs_.load(std::memory_order_acquire);
    }
    void CheckAndroidPreroll() noexcept {
        const auto ready = AndroidReadyTick();
        if (AndroidStartupWindowMs() != DlnaStartupClock::kSeekWindowMs || !ready ||
            GetTickCount64() < ready + 120) return;
        // Play is still waiting for more media. Let a five-second renderer
        // fill at accelerated speed, then retire its credit as on cold start.
        androidStartupWindowMs_.store(DlnaStartupClock::kWindowMs, std::memory_order_release);
    }
    bool BeginAndroidPull() noexcept {
        if (!androidStartup_) return false;
        std::uint64_t expected = 0;
        return androidPullTick_.compare_exchange_strong(expected, GetTickCount64());
    }
    bool NeedsStartupPcm() const noexcept {
        const auto tick = androidPullTick_.load(std::memory_order_acquire);
        if (!tick || GetTickCount64() - tick >= 2000 || !bytesPerFrame_) return false;
        const auto rate = static_cast<std::uint64_t>(format_.sampleRate);
        const auto byteRate = androidByteRate_ ? androidByteRate_ : rate * bytesPerFrame_;
        return BytesWritten() < byteRate * AndroidStartupWindowMs() / 1000 &&
               UnsentFrames() < rate / 2;
    }
    // Count the primary Android GET only. Probes and Range retries must not
    // earn another burst or be mistaken for audio available to the player.
    void NoteAndroidProgress(std::uint64_t payload, std::uint64_t bytesPerSecond) noexcept {
        const auto startupDurationMs = std::min<std::uint32_t>(AndroidStartupWindowMs(), 5000u);
        const auto startupBytes = bytesPerSecond * startupDurationMs / 1000u;
        if (!bytesPerSecond || payload < startupBytes) return;
        androidSentMs_.store(payload * 1000 / bytesPerSecond, std::memory_order_release);
        if (!androidReadyTick_.load(std::memory_order_relaxed))
            androidReadyTick_.store(std::max<std::uint64_t>(GetTickCount64(), androidEarliestStart_),
                                    std::memory_order_release);
    }
    std::uint64_t AndroidReadyTick() const noexcept {
        return androidReadyTick_.load(std::memory_order_acquire);
    }
    std::uint64_t AndroidSentMs() const noexcept {
        return androidSentMs_.load(std::memory_order_acquire);
    }
    static constexpr std::uint64_t kWavHeaderBytes = 44; // no-metadata default
    std::uint64_t HeaderBytes() const noexcept { return wavPrefix_.size(); }
    const std::vector<BYTE>& WavPrefix() const noexcept { return wavPrefix_; }

    bool Append(const BYTE* data, std::size_t bytes, bool endOfStream) noexcept;

    // Pin the ring's pages so a reader thread cannot fault on them. Best
    // effort: the stream works unchanged when the lock is refused.
    bool LockMemory() noexcept;

    // An independent reader over this session's ring. Constructed by the HTTP
    // server per accepted GET and released when that connection ends.
    class Reader final {
    public:
        Reader(Reader&&) noexcept;
        Reader& operator=(Reader&&) noexcept;
        Reader(const Reader&) = delete;
        Reader& operator=(const Reader&) = delete;
        ~Reader();

        // Copies up to maxBytes. Returns false on abort or timeout with no data.
        bool Read(BYTE* destination, std::size_t maxBytes, std::size_t& written,
                  bool& endOfStream, std::uint32_t timeoutMs) noexcept;

    private:
        friend class DlnaStreamSession;
        Reader(DlnaStreamSession& session, std::uint64_t readerId,
               std::uint64_t cursor) noexcept;
        void Detach() noexcept;

        DlnaStreamSession* session_{};
        std::uint64_t readerId_{};
        std::uint64_t cursor_{};
    };

    // A reader positioned at an absolute entity offset (WAV header included).
    // Renderers re-request the payload at HeaderBytes() after probing,
    // so the server must be able to attach at an offset that is behind the
    // producer. `reachable` is false when that offset has already been
    // reclaimed; the caller then answers 416 instead of serving wrong bytes.
    Reader NewReaderAt(std::uint64_t entityOffset, bool& reachable) noexcept;
    // Live streams have no addressable byte 0 once the ring has advanced: a
    // renderer that connects late (or reconnects after its own buffer pause)
    // must start at the oldest byte still retained, exactly like joining a
    // broadcast. Never reports "unreachable".
    Reader NewLiveReader() noexcept;
    // Resume at an absolute byte offset. Offsets at the current live edge
    // (produced, with no buffered bytes yet) are valid: the reader waits for
    // the next produced bytes. Only offsets behind the retained window are
    // unsatisfiable.
    Reader NewLiveReaderAt(std::uint64_t entityOffset, bool& reachable) noexcept;
    std::uint64_t OldestByte() const noexcept;
    // Largest recorded FLAC frame start <= offset (used to align a 206 resume
    // to a decodable boundary).
    std::uint64_t FrameStartAtOrBefore(std::uint64_t offset) const noexcept;
    // Wake a producer blocked in Append without aborting the session (the
    // graceful phase of Stop).
    void RequestAppendCancel() noexcept;
    // Clear a previous graceful cancel when the same session is resumed.
    void ResetAppendCancel() noexcept;
    // A byte-range GET that includes PCM means the renderer has committed to
    // the real pull; prefix-only probes must not call this. Without
    // this a renderer that asks for "bytes=0-" would stall the producer
    // forever once the ring filled.
    void MarkRangeRequested() noexcept;
    bool Aborted() const noexcept { return aborted_.load(std::memory_order_acquire); }
    void Abort() noexcept;

    std::size_t BufferedBytes() const noexcept;
    // Total bytes appended by the producer so far (the live stream's current
    // extent; used for 416 Content-Range on unsatisfiable range requests).
    std::uint64_t ProducedBytes() const noexcept {
        std::lock_guard lock(mutex_);
        return produced_;
    }
    std::uint64_t BytesServed() const noexcept {
        return bytesServed_.load(std::memory_order_acquire);
    }
    std::uint64_t BytesWritten() const noexcept {
        return bytesWritten_.load(std::memory_order_acquire);
    }
    // File payload only. Replayed probe data and retained Range history are
    // not outstanding audio. A second GET must not advance the clock twice.
    void NotePayloadSent(std::uint64_t startOffset, std::uint64_t endOffset) noexcept {
        auto last = sentThrough_.load(std::memory_order_relaxed);
        // A suffix-only probe must never certify a hole in the middle.
        while (startOffset <= last && last < endOffset && !sentThrough_.compare_exchange_weak(
                   last, endOffset, std::memory_order_release, std::memory_order_relaxed)) {}
    }
    bool SentThrough(std::uint64_t offset) const noexcept {
        return sentThrough_.load(std::memory_order_acquire) >= offset;
    }
    std::uint64_t UnsentFrames() const noexcept {
        // File FLAC is verbatim, so the few framing bytes per 4096 samples
        // only affect the current backlog estimate. Live FLAC is variable-rate.
        if (!bytesPerFrame_ || shape_ == DlnaStreamShape::FlacLive) return 0;
        const auto written = BytesWritten();
        const auto sent = sentThrough_.load(std::memory_order_acquire);
        return written > sent ? (written - sent) / bytesPerFrame_ : 0;
    }
    bool AllPayloadSent() const noexcept {
        return EndOfStream() && SentThrough(BytesWritten());
    }
    // Total readers ever created for this session, including ones that have
    // since detached. The DlnaSink startup gate uses this to tell "the
    // renderer connected" apart from "the renderer is actively draining",
    // which BytesServed conflates and which made WAV-mode attempts fail even
    // though the RIFF header had already been delivered.
    std::uint64_t ReadersCreated() const noexcept {
        return readersCreated_.load(std::memory_order_acquire);
    }
    bool EndOfStream() const noexcept {
        return endOfStream_.load(std::memory_order_acquire);
    }
    bool Finished() const noexcept {
        return endOfStream_.load(std::memory_order_acquire) && BufferedBytes() == 0;
    }
    // Set by the HTTP sender once the whole declared entity has been written
    // to the renderer (reason=complete). The sink's auto-advance uses this as
    // the track boundary: the renderer owns the complete track from here on,
    // so handing it the next URL can no longer truncate anything still in
    // flight. Distinct from EndOfStream(), which marks the producer's EOF.
    void MarkDelivered() noexcept { delivered_.store(true, std::memory_order_release); }
    bool Delivered() const noexcept { return delivered_.load(std::memory_order_acquire); }
    std::uint32_t BytesPerFrame() const noexcept { return bytesPerFrame_; }
    std::uint32_t CapacityBytes() const noexcept { return capacityBytes_; }

private:
    bool ReadAt(std::uint64_t cursor, BYTE* destination, std::size_t maxBytes,
                std::size_t& written, bool& endOfStream, std::uint32_t timeoutMs) noexcept;
    // mutex_ must be held. Bytes are reclaimed only after every active reader
    // has advanced past them; with no readers, live data need not be retained.
    void ReclaimLocked() noexcept;
    // Called with mutex_ held.
    bool HasActiveReaderLocked(std::uint64_t now) const noexcept;
    void DropOldestLocked(std::size_t bytes) noexcept;

    // Per-reader tracking. `lastActiveTick` is refreshed on every successful
    // Read so ReclaimLocked can tell a live playback cursor from a stalled
    // probe. A probe that never drains would otherwise pin `reclaimTo` at its
    // initial cursor forever, the ring would fill, and the producer would
    // block even though the real reader is hungry.
    struct ReaderState {
        std::uint64_t cursor{};
        std::uint64_t lastActiveTick{};
        // When this reader attached. Reclaim is suppressed while any reader is
        // younger than kReaderProbeGraceMs: renderers probe with a short GET
        // (LightningPlayer reads 128 KB and hangs up), and letting that probe
        // advance the retained head made the subsequent real GET start after
        // the probe bytes - audibly eating the start of the track.
        std::uint64_t createdTick{};
    };
    // Readers idle longer than this are excluded from the reclaim minimum.
    // Two seconds is well above any legitimate renderer read interval and
    // well below the time it takes a stalled probe to fill the ring.
    static constexpr std::uint64_t kReaderStallMs = 2000;
    // No reclaim at all during a reader's first five seconds. A renderer probe
    // reads ~128 KB *at stream rate* (about 3.3 s at 320 kbps, 1-1.5 s for
    // typical lossless FLAC), so a shorter grace lets the probe's cursor move
    // the retained head and the real GET then starts after the probe bytes -
    // audibly eating the start of the track. The ring holds 8+ seconds, so the
    // producer can run through the grace window without losing anything.
    static constexpr std::uint64_t kReaderProbeGraceMs = 5000;

    std::wstring token_;
    PcmFormat format_{};
    DlnaStreamShape shape_{DlnaStreamShape::WavFile};
    std::wstring mime_;
    std::wstring contentFeatures_;
    std::uint64_t totalBytes_{};
    std::vector<BYTE> wavPrefix_; // constructed once, before AddSession/publication
    std::uint32_t bytesPerFrame_{};
    std::uint32_t capacityBytes_{};
    std::vector<BYTE> ring_;
    std::size_t head_{};
    std::size_t size_{};
    mutable std::mutex mutex_;
    std::condition_variable dataReady_;
    std::condition_variable spaceReady_;
    std::atomic<bool> aborted_{false};
    std::atomic<bool> appendCancelled_{false};
    std::atomic<bool> endOfStream_{false};
    std::atomic<bool> delivered_{false};
    std::atomic<std::uint64_t> bytesServed_{0};
    std::atomic<std::uint64_t> bytesWritten_{0};
    std::atomic<std::uint64_t> sentThrough_{0};
    bool androidStartup_{};
    std::atomic<std::uint32_t> androidStartupWindowMs_{DlnaStartupClock::kWindowMs};
    std::uint64_t androidByteRate_{};
    std::uint64_t androidEarliestStart_{};
    std::atomic<std::uint64_t> androidPullTick_{};
    std::atomic<std::uint64_t> androidReadyTick_{};
    std::atomic<std::uint64_t> androidSentMs_{};
    std::atomic<std::uint64_t> readersCreated_{0};
    // Absolute byte offset one past the newest byte in the ring. Each active
    // reader ID maps to its absolute read cursor; the oldest retained byte is
    // produced_ - size_. A reader's unread data cannot be reclaimed.
    std::uint64_t produced_{0};
    // Set once a renderer issues a byte-range request; until then a
    // file-shaped session must not discard the head of the stream.
    bool rangeRequested_{false};
    std::map<std::uint64_t, ReaderState> readers_;
    std::uint64_t lastReaderDetachedTick_{};
    std::uint64_t nextReaderId_{1};
    // Absolute offsets at which each Append began. For live FLAC these are
    // frame boundaries, so a 206 resume can be aligned to a decodable start.
    // Kept bounded and pruned against the retained window.
    std::deque<std::uint64_t> frameStarts_;
};

// Minimal HTTP/1.1 streaming server. It intentionally supports only GET/HEAD
// for /ame/<session-token> and bounded /artwork/<opaque-token> assets. Each
// response closes the connection at end of stream/body.
class DlnaStreamServer final {
public:
    DlnaStreamServer() = default;
    ~DlnaStreamServer();

    DlnaStreamServer(const DlnaStreamServer&) = delete;
    DlnaStreamServer& operator=(const DlnaStreamServer&) = delete;

    bool Start(const std::wstring& bindAddress, std::uint16_t& port,
               std::wstring& error) noexcept;
    void Stop() noexcept;

    std::wstring BaseUrl() const;
    bool Running() const noexcept;

    // Copies at most 2 MiB of PNG/JPEG data; MIME is inferred from its signature,
    // never trusted from the hint. Returns a full same-listener URL, or empty
    // on invalid data / stopped server / allocation failure. Retains the newest
    // 8 images (at most 16 MiB), independent of audio-session removal.
    std::wstring AddArtwork(const std::vector<BYTE>& bytes, const std::wstring& mime);

    void AddSession(const std::shared_ptr<DlnaStreamSession>& session);
    void RemoveSession(const std::wstring& token);
    std::uint64_t BytesServed() const noexcept;
    // Live-mode alias: `alias` resolves to the session the renderer should
    // pull *right now*. The alias persists across per-track session rotation,
    // so the URL handed to the playlist never expires mid-playback and the
    // 410-storm class of failure cannot occur. Re-pointing is atomic from the
    // reader's perspective: a GET either lands on the old session (which is
    // already sealed EOS and drains cleanly) or on the new one.
    void SetAliasSession(const std::wstring& alias,
                         const std::shared_ptr<DlnaStreamSession>& session);
    void RemoveAlias(const std::wstring& alias);
    std::shared_ptr<DlnaStreamSession> FindSession(const std::wstring& token) const;

    static std::vector<BYTE> WavHeader(const PcmFormat& format,
                                       std::uint64_t totalBytes,
                                       const std::vector<BYTE>& wavMetadata = {});
    static std::wstring ContentType(const PcmFormat& format, DlnaStreamShape shape);

private:
    struct State;
    std::atomic<std::shared_ptr<State>> state_;
};

} // namespace ammod::audio_v2
