#include <winsock2.h>
#include <ws2tcpip.h>

#include "DlnaStreamServer.h"

#include "DlnaLog.h"
#include "MemoryLock.h"
#include "../WavMetadata.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <optional>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <limits>
#include <stdexcept>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace ammod::audio_v2 {
namespace {

constexpr std::uint32_t kMaxHttpHeaderBytes = 4096;
constexpr std::uint32_t kSendChunkBytes = 65536;
constexpr std::uint32_t kMaxSessionBytes = 32u * 1024u * 1024u;
constexpr std::size_t kMaxArtworkBytes = 2u * 1024u * 1024u;
constexpr std::size_t kMaxArtworkCount = 8;
constexpr std::size_t kMaxArtworkCacheBytes = 16u * 1024u * 1024u;

// Signature checks only, not an image decoder: no supplied MIME can inject an
// HTTP header or expose arbitrary HTML/SVG through this listener.
const wchar_t* ArtworkContentType(const std::vector<BYTE>& bytes) noexcept {
    static constexpr BYTE png[] = {0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a};
    if (bytes.size() >= sizeof(png) &&
        std::memcmp(bytes.data(), png, sizeof(png)) == 0) return L"image/png";
    if (bytes.size() >= 3 && bytes[0] == 0xff && bytes[1] == 0xd8 &&
        bytes[2] == 0xff) return L"image/jpeg";
    return nullptr;
}

std::string NewArtworkPath() {
    GUID guid{};
    // Do not fall back to a predictable counter or shared URL on failure.
    if (FAILED(CoCreateGuid(&guid))) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string path = "/artwork/";
    const auto* bytes = reinterpret_cast<const BYTE*>(&guid);
    for (std::size_t i = 0; i != sizeof(guid); ++i) {
        path.push_back(hex[bytes[i] >> 4]);
        path.push_back(hex[bytes[i] & 0x0f]);
    }
    return path;
}

bool EnsureWinsock() {
    static std::once_flag once;
    static bool ready = false;
    std::call_once(once, [] {
        WSADATA data{};
        ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    });
    return ready;
}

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

bool SendAll(SOCKET socket, const void* data, std::size_t bytes) {
    const auto* cursor = static_cast<const char*>(data);
    while (bytes != 0) {
        const int sent = send(socket, cursor, static_cast<int>(bytes), 0);
        if (sent <= 0) return false;
        cursor += sent;
        bytes -= static_cast<std::size_t>(sent);
    }
    return true;
}

// One HTTP/1.1 chunk: hex length, CRLF, payload, CRLF.

std::string HttpDate() {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    static const char* const days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    char buffer[64]{};
    (void)std::snprintf(buffer, sizeof(buffer), "%s, %02u %s %04u %02u:%02u:%02u GMT",
                        days[st.wDayOfWeek % 7], st.wDay, months[(st.wMonth + 11) % 12],
                        st.wYear, st.wHour, st.wMinute, st.wSecond);
    return buffer;
}

std::wstring CommonHeaders() {
    std::wstring headers;
    headers += L"Date: ";
    const std::string date = HttpDate();
    headers.append(date.begin(), date.end());
    headers += L"\r\n";
    // Some renderers use the Server banner to pick a compatibility profile.
    headers += L"Server: AMExclusive/0.3.0 UPnP/1.0 DLNADOC/1.50\r\n";
    return headers;
}

std::string_view TrimHttpSpace(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
    return value;
}

bool HttpEquals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i != a.size(); ++i) {
        const char ch = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] + ('a' - 'A')) : a[i];
        if (ch != b[i]) return false;
    }
    return true;
}

bool ParseUnsigned(std::string_view text, std::uint64_t& value) noexcept {
    if (text.empty()) return false;
    value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const auto digit = static_cast<unsigned>(ch - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return true;
}

// One bounded file range. Reject malformed, overflowing, duplicate, or multipart
// fields instead of accidentally answering a full 200 to a partial request.
bool ParseFileRange(std::string_view request, std::uint64_t total,
                    std::uint64_t& first, std::uint64_t& last, bool& present) noexcept {
    first = 0; last = total - 1; present = false;
    auto position = request.find("\r\n");
    if (position == std::string_view::npos) return false;
    position += 2;
    while (position < request.size()) {
        const auto end = request.find("\r\n", position);
        if (end == std::string_view::npos) return false;
        if (end == position) break;
        const auto line = request.substr(position, end - position);
        position = end + 2;
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || !HttpEquals(line.substr(0, colon), "range")) continue;
        if (present) return false;
        present = true;
        auto value = TrimHttpSpace(line.substr(colon + 1));
        if (value.size() < 6 || !HttpEquals(value.substr(0, 6), "bytes=")) return false;
        value.remove_prefix(6);
        const auto dash = value.find('-');
        if (dash == std::string_view::npos) return false;
        const auto left = value.substr(0, dash);
        const auto right = value.substr(dash + 1);
        if (left.empty()) {
            std::uint64_t suffix = 0;
            if (!ParseUnsigned(right, suffix) || suffix == 0) return false;
            first = suffix >= total ? 0 : total - suffix;
        } else {
            if (!ParseUnsigned(left, first) || first >= total) return false;
            if (!right.empty()) {
                if (!ParseUnsigned(right, last) || last < first) return false;
                last = std::min(last, total - 1);
            }
        }
    }
    return first <= last;
}

void WriteLE16(std::vector<BYTE>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<BYTE>(value & 0xFF));
    bytes.push_back(static_cast<BYTE>((value >> 8) & 0xFF));
}

void WriteLE32(std::vector<BYTE>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<BYTE>(value & 0xFF));
    bytes.push_back(static_cast<BYTE>((value >> 8) & 0xFF));
    bytes.push_back(static_cast<BYTE>((value >> 16) & 0xFF));
    bytes.push_back(static_cast<BYTE>((value >> 24) & 0xFF));
}

} // namespace

DlnaStreamSession::DlnaStreamSession(std::wstring token, PcmFormat format,
                                     DlnaStreamShape shape,
                                     std::uint32_t capacityBytes,
                                     std::wstring contentFeatures,
                                     std::uint64_t totalBytes,
                                     std::vector<BYTE> wavMetadata)
    : token_(std::move(token)), format_(format), shape_(shape),
      contentFeatures_(std::move(contentFeatures)),
      totalBytes_(shape == DlnaStreamShape::WavFile
                      ? std::max<std::uint64_t>(totalBytes, kWavHeaderBytes + 4)
                      : totalBytes),
      bytesPerFrame_(static_cast<std::uint32_t>(format.channels) *
                     (static_cast<std::uint32_t>(format.containerBits) / 8u)),
      capacityBytes_(std::max<std::uint32_t>(256u * 1024u,
                                             std::min<std::uint32_t>(capacityBytes, kMaxSessionBytes))),
      ring_(capacityBytes_) {
    if (shape_ == DlnaStreamShape::WavFile) {
        if (!metadata::IsWavId3Chunk(wavMetadata)) wavMetadata.clear();
        constexpr auto maxRiffTotal = std::uint64_t(std::numeric_limits<std::uint32_t>::max()) + 8;
        if (totalBytes_ > maxRiffTotal - wavMetadata.size()) {
            throw std::length_error("WAV entity exceeds RIFF 32-bit size");
        }
        totalBytes_ += wavMetadata.size();
        wavPrefix_ = DlnaStreamServer::WavHeader(format_, totalBytes_, wavMetadata);
    }
}

DlnaStreamSession::~DlnaStreamSession() = default;

std::size_t DlnaStreamSession::BufferedBytes() const noexcept {
    std::lock_guard lock(mutex_);
    return size_;
}

bool DlnaStreamSession::LockMemory() noexcept {
    if (ring_.empty()) return false;
    return LockBuffer(ring_.data(), ring_.size());
}

bool DlnaStreamSession::Append(const BYTE* data, std::size_t bytes,
                               bool endOfStream) noexcept {
    try {
        std::unique_lock lock(mutex_);
        if (shape_ == DlnaStreamShape::FlacLive && bytes != 0) {
            // One Append == one FLAC frame for the live shape; remember its
            // absolute start so a 206 resume can align to a decodable frame.
            frameStarts_.push_back(produced_);
            const std::uint64_t oldest = produced_ - size_;
            while (!frameStarts_.empty() && frameStarts_.front() < oldest) {
                frameStarts_.pop_front();
            }
            if (frameStarts_.size() > 4096) frameStarts_.pop_front();
        }
        std::size_t remaining = bytes;
        std::size_t offset = 0;
        while (remaining != 0 && !aborted_.load(std::memory_order_acquire) &&
               !appendCancelled_.load(std::memory_order_acquire)) {
            // Check space before waiting, then re-check after waking. Readers
            // notify spaceReady_ after advancing the global retained window;
            // the timed wait is only a fallback for abort and missed wakeups.
            const std::size_t freeBytes = capacityBytes_ - size_;
            if (freeBytes == 0) {
                // A queued successor or a short probe still needs byte zero.
                // A disconnected playback GET instead gets the retained ring
                // and a reconnect window, never 64 MiB of accumulating delay.
                if (readers_.empty() && lastReaderDetachedTick_ &&
                    sentThrough_.load(std::memory_order_acquire) >= 512u * 1024u) {
                    if (GetTickCount64() - lastReaderDetachedTick_ >= kReaderProbeGraceMs) {
                        LogDlnaLine(L"playback reader disconnected, reconnect grace expired token=" + token_);
                        return false;
                    }
                    spaceReady_.wait_for(lock, std::chrono::milliseconds(20));
                    continue;
                }
                // A Range reader can consume the entire ring within its probe
                // grace. Recheck after the grace even if no new Read can finish.
                if (!readers_.empty()) {
                    ReclaimLocked();
                    if (size_ < capacityBytes_) continue;
                }
                // When no reader has connected yet (e.g. track queued in OpenHome before previous track finishes),
                // dynamically expand the ring up to 64MB so the producer never wedges on prebuffered audio.
                if (readers_.empty() && capacityBytes_ < 64u * 1024u * 1024u) {
                    const std::size_t newCap = std::min<std::size_t>(capacityBytes_ * 2u, 64u * 1024u * 1024u);
                    if (newCap > capacityBytes_) {
                        if (head_ == 0) {
                            ring_.resize(newCap);
                        } else {
                            std::vector<BYTE> newRing(newCap);
                            const std::size_t first = std::min(size_, capacityBytes_ - head_);
                            std::memcpy(newRing.data(), ring_.data() + head_, first);
                            if (size_ > first) {
                                std::memcpy(newRing.data() + first, ring_.data(), size_ - first);
                            }
                            ring_ = std::move(newRing);
                            head_ = 0;
                        }
                        capacityBytes_ = static_cast<std::uint32_t>(newCap);
                        continue;
                    }
                }
                if (shape_ == DlnaStreamShape::FlacLive &&
                    !HasActiveReaderLocked(GetTickCount64())) {
                    // Broadcast semantics: a renderer that stopped reading
                    // is owed nothing. Drop the oldest bytes instead of
                    // freezing the producer (which would back-pressure P0,
                    // freeze capture and wedge Stop's JoinProducer).
                    DropOldestLocked(std::min<std::size_t>(
                        capacityBytes_ / 8u, size_));
                    continue;
                }
                spaceReady_.wait_for(lock, std::chrono::milliseconds(20));
                continue;
            }
            const std::size_t take = std::min(remaining, freeBytes);
            const std::size_t tail = (head_ + size_) % capacityBytes_;
            const std::size_t first = std::min(take, capacityBytes_ - tail);
            std::memcpy(ring_.data() + tail, data + offset, first);
            if (take > first) {
                std::memcpy(ring_.data(), data + offset + first, take - first);
            }
            size_ += take;
            produced_ += take;
            offset += take;
            remaining -= take;
            bytesWritten_.fetch_add(take, std::memory_order_acq_rel);
            dataReady_.notify_all();
        }
        if (endOfStream) {
            endOfStream_.store(true, std::memory_order_release);
            dataReady_.notify_all();
        }
        return !aborted_.load(std::memory_order_acquire) &&
               !appendCancelled_.load(std::memory_order_acquire);
    } catch (...) {
        return false;
    }
}

bool DlnaStreamSession::ReadAt(std::uint64_t cursor, BYTE* destination,
                               std::size_t maxBytes, std::size_t& written,
                               bool& endOfStream, std::uint32_t timeoutMs) noexcept {
    written = 0;
    endOfStream = false;
    if (!destination || maxBytes == 0) return false;
    std::unique_lock lock(mutex_);
    // Only [produced_ - size_, produced_] is retained. capacityBytes_ is the
    // allocated ring size, not the valid-data size: using it here would allow
    // reads from bytes that have already been reclaimed. The bound remains
    // exclusive, so the oldest retained byte is still a valid read position.
    if (cursor > produced_ || produced_ - cursor > size_) {
        // Distinguish an unrecoverable cursor fault from a plain read timeout.
        // The HTTP caller closes this connection instead of retrying forever.
        endOfStream = true;
        return false;
    }
    dataReady_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return aborted_.load(std::memory_order_acquire) || produced_ != cursor ||
               endOfStream_.load(std::memory_order_acquire);
    });
    if (aborted_.load(std::memory_order_acquire)) return false;
    // Re-validate after the wait. The single-thread-per-Reader invariant means
    // no concurrent reclaim can move `oldest` past this cursor today, but the
    // check is cheap and prevents a uint64 underflow in `cursor - oldest` if
    // that invariant is ever relaxed (shared readers, re-attach, etc.).
    if (cursor > produced_ || produced_ - cursor > size_) {
        endOfStream = true;
        return false;
    }
    // A drained ring is not end-of-stream. The producer only raises that flag
    // once the track is genuinely over, so a cursor that has caught up with
    // `produced_` while the flag is clear is reported as a timeout and the
    // caller keeps waiting.
    if (produced_ == cursor) {
        endOfStream = endOfStream_.load(std::memory_order_acquire);
        return endOfStream;
    }
    const auto available = produced_ - cursor;
    const std::size_t take = static_cast<std::size_t>(
        std::min<std::uint64_t>(maxBytes, available));
    // Translate the absolute cursor into a ring offset. The validity check
    // above guarantees that cursor is inside the retained window.
    const std::uint64_t oldest = produced_ - size_;
    const std::size_t offset = static_cast<std::size_t>(
        (head_ + static_cast<std::size_t>(cursor - oldest)) % capacityBytes_);
    const std::size_t first = std::min(take, capacityBytes_ - offset);
    std::memcpy(destination, ring_.data() + offset, first);
    if (take > first) {
        std::memcpy(destination + first, ring_.data(), take - first);
    }
    written = take;
    bytesServed_.fetch_add(take, std::memory_order_acq_rel);
    return true;
}

void DlnaStreamSession::ReclaimLocked() noexcept {
    if (size_ == 0) return;
    // File-shaped sessions keep byte 0 addressable until a reader actually
    // asks for a byte range (or has committed to a streaming pull past 512 KB);
    // see NewReaderAt.
    const bool isFileShape =
        (shape_ == DlnaStreamShape::WavFile || shape_ == DlnaStreamShape::FlacFile) &&
        totalBytes_ > (shape_ == DlnaStreamShape::WavFile ? HeaderBytes() : kWavHeaderBytes);
    if (isFileShape && !rangeRequested_) {
        bool hasCommittedReader = false;
        for (const auto& entry : readers_) {
            if (entry.second.cursor >= 512 * 1024) {
                hasCommittedReader = true;
                break;
            }
        }
        if (!hasCommittedReader) return;
    }
    const std::uint64_t oldest = produced_ - size_;
    const std::uint64_t now = GetTickCount64();
    // Probe grace: a freshly attached reader may be a renderer's short probe
    // connection (LightningPlayer reads ~128 KB then resets). Reclaiming on
    // its cursor would move the head past audio the following real GET still
    // needs, so nothing is released until every reader has been attached for
    // at least kReaderProbeGraceMs. The ring is sized in seconds and the
    // producer runs at 1x, so this cannot overflow during the grace window.
    for (const auto& entry : readers_) {
        if (now - entry.second.createdTick < kReaderProbeGraceMs) return;
    }
    // A reader that has not advanced for kReaderStallMs is a candidate for
    // being an abandoned probe. But real renderers also legitimately read
    // ahead and then pause for seconds while they play from their own buffer,
    // so a stalled reader must only be ignored when at least one OTHER reader
    // is actively draining (the probe-starves-playback case). If every reader
    // is idle we reclaim nothing: their unread data is still owed to them and
    // discarding it would fault their cursors and cut playback.
    bool anyActive = false;
    for (const auto& entry : readers_) {
        if (now - entry.second.lastActiveTick <= kReaderStallMs) {
            anyActive = true;
            break;
        }
    }
    if (!anyActive) return;
    std::uint64_t reclaimTo = produced_;
    for (const auto& entry : readers_) {
        if (now - entry.second.lastActiveTick > kReaderStallMs) continue;
        reclaimTo = std::min(reclaimTo, entry.second.cursor);
    }
    if (reclaimTo <= oldest) return;
    const std::size_t consumed = static_cast<std::size_t>(
        std::min<std::uint64_t>(reclaimTo - oldest, size_));
    head_ = (head_ + consumed) % capacityBytes_;
    size_ -= consumed;
    // Space has actually been released; merely copying bytes for one reader is
    // not sufficient when other readers still need their independent cursors.
    spaceReady_.notify_all();
}

DlnaStreamSession::Reader::Reader(DlnaStreamSession& session, std::uint64_t readerId,
                                  std::uint64_t cursor) noexcept
    : session_(&session), readerId_(readerId), cursor_(cursor) {}

DlnaStreamSession::Reader::Reader(Reader&& other) noexcept
    : session_(other.session_), readerId_(other.readerId_), cursor_(other.cursor_) {
    other.session_ = nullptr;
    other.readerId_ = 0;
}

DlnaStreamSession::Reader& DlnaStreamSession::Reader::operator=(Reader&& other) noexcept {
    if (this != &other) {
        Detach();
        session_ = other.session_;
        readerId_ = other.readerId_;
        cursor_ = other.cursor_;
        other.session_ = nullptr;
        other.readerId_ = 0;
    }
    return *this;
}

DlnaStreamSession::Reader::~Reader() {
    Detach();
}

void DlnaStreamSession::Reader::Detach() noexcept {
    if (!session_) return;
    {
        std::lock_guard lock(session_->mutex_);
        if (readerId_ != 0 && session_->readers_.erase(readerId_) && session_->readers_.empty()) {
            session_->lastReaderDetachedTick_ = GetTickCount64();
            session_->spaceReady_.notify_all();
        }
        session_->ReclaimLocked();
    }
    session_ = nullptr;
    readerId_ = 0;
}

bool DlnaStreamSession::Reader::Read(BYTE* destination, std::size_t maxBytes,
                                    std::size_t& written, bool& endOfStream,
                                    std::uint32_t timeoutMs) noexcept {
    if (!session_ || readerId_ == 0) {
        written = 0;
        // Any early-out here is unrecoverable: a moved-from or never-registered
        // Reader will not become valid on retry. Reporting eos=false used to
        // make the HTTP loop `continue` forever on a detached reader.
        endOfStream = true;
        return false;
    }
    // Refresh liveness on every poll, not only when bytes were delivered. The
    // genuinely stalled case is a renderer that stops draining the socket: our
    // HTTP thread then blocks inside SendChunk and never reaches this point, so
    // its lastActiveTick goes stale and ReclaimLocked can route around it. A
    // reader that is still polling but momentarily sees an empty ring (slow
    // producer) must NOT be mistaken for stalled, or its pending bytes would be
    // reclaimed out from under it and fault the connection.
    {
        std::lock_guard lock(session_->mutex_);
        const auto found = session_->readers_.find(readerId_);
        if (found != session_->readers_.end()) {
            found->second.lastActiveTick = GetTickCount64();
        }
    }
    const bool ok = session_->ReadAt(cursor_, destination, maxBytes, written,
                                     endOfStream, timeoutMs);
    if (written != 0) {
        cursor_ += written;
        std::lock_guard lock(session_->mutex_);
        const auto found = session_->readers_.find(readerId_);
        if (found != session_->readers_.end()) {
            found->second.cursor = cursor_;
            found->second.lastActiveTick = GetTickCount64();
        }
        session_->ReclaimLocked();
    }
    return ok;
}


DlnaStreamSession::Reader DlnaStreamSession::NewReaderAt(std::uint64_t entityOffset,
                                                         bool& reachable) noexcept {
    std::lock_guard lock(mutex_);
    // The immutable WAV prefix is outside the PCM ring. FLAC has prefix size
    // zero and already carries its own container, so its offsets are unchanged.
    const std::uint64_t prefix = HeaderBytes();
    const std::uint64_t cursor = entityOffset > prefix ? entityOffset - prefix : 0;
    // A renderer that asks for a byte offset has committed to the real pull;
    // only from that moment may the ring discard the head of the stream. Until
    // then the entity must stay addressable from byte 0, because the probe
    // connections that precede it read a few tens of KB and hang up - if those
    // were allowed to reclaim, the subsequent payload range would land
    // outside the retained window and be answered with 416.
    const std::uint64_t oldest = produced_ - size_;
    if (cursor > produced_ || cursor < oldest) {
        // Already reclaimed (or beyond the producer). The renderer asked for a
        // window this live ring no longer holds; the caller answers 416 rather
        // than serving bytes from the wrong position.
        reachable = false;
        return Reader(*this, 0, cursor);
    }
    const std::uint64_t readerId = nextReaderId_++;
    try {
        readers_.emplace(readerId, ReaderState{cursor, GetTickCount64(), GetTickCount64()});
    } catch (...) {
        reachable = false;
        return Reader(*this, 0, cursor);
    }
    readersCreated_.fetch_add(1, std::memory_order_release);
    reachable = true;
    ReclaimLocked();
    return Reader(*this, readerId, cursor);
}

DlnaStreamSession::Reader DlnaStreamSession::NewLiveReader() noexcept {
    std::lock_guard lock(mutex_);
    // The live cursor is the oldest retained byte, not 0. A renderer may
    // connect after prebuffering, pause its own pull for a while, or reconnect
    // after a clean EOF; all of those are normal for a broadcast and must
    // attach to whatever is currently buffered.
    const std::uint64_t cursor = produced_ - size_;
    const std::uint64_t readerId = nextReaderId_++;
    try {
        readers_.emplace(readerId, ReaderState{cursor, GetTickCount64(), GetTickCount64()});
    } catch (...) {
        return Reader(*this, 0, cursor);
    }
    readersCreated_.fetch_add(1, std::memory_order_release);
    ReclaimLocked();
    return Reader(*this, readerId, cursor);
}

bool DlnaStreamSession::HasActiveReaderLocked(std::uint64_t now) const noexcept {
    for (const auto& entry : readers_) {
        if (now - entry.second.lastActiveTick <= kReaderStallMs) return true;
    }
    return false;
}

void DlnaStreamSession::DropOldestLocked(std::size_t bytes) noexcept {
    const std::size_t drop = std::min(bytes, size_);
    if (drop == 0) return;
    head_ = (head_ + drop) % capacityBytes_;
    size_ -= drop;
    spaceReady_.notify_all();
}

void DlnaStreamSession::RequestAppendCancel() noexcept {
    appendCancelled_.store(true, std::memory_order_release);
    spaceReady_.notify_all();
    dataReady_.notify_all();
}

void DlnaStreamSession::ResetAppendCancel() noexcept {
    appendCancelled_.store(false, std::memory_order_release);
}

std::uint64_t DlnaStreamSession::OldestByte() const noexcept {
    std::lock_guard lock(mutex_);
    return produced_ - size_;
}

std::uint64_t DlnaStreamSession::FrameStartAtOrBefore(
    std::uint64_t offset) const noexcept {
    std::lock_guard lock(mutex_);
    for (auto it = frameStarts_.rbegin(); it != frameStarts_.rend(); ++it) {
        if (*it <= offset) return *it;
    }
    return produced_ - size_;
}

DlnaStreamSession::Reader DlnaStreamSession::NewLiveReaderAt(
    std::uint64_t entityOffset, bool& reachable) noexcept {
    std::lock_guard lock(mutex_);
    const std::uint64_t oldest = produced_ - size_;
    // An offset at the live edge is valid: the reader will wait for the next
    // bytes the producer appends.
    reachable = entityOffset >= oldest && entityOffset <= produced_;
    if (!reachable) return Reader(*this, 0, 0);
    const std::uint64_t readerId = nextReaderId_++;
    const auto now = GetTickCount64();
    try {
        readers_.emplace(readerId, ReaderState{entityOffset, now, now});
    } catch (...) {
        return Reader(*this, 0, entityOffset);
    }
    readersCreated_.fetch_add(1, std::memory_order_release);
    ReclaimLocked();
    return Reader(*this, readerId, entityOffset);
}

void DlnaStreamSession::MarkRangeRequested() noexcept {
    // Flip the flag only. Reclaiming here would run against the cursors of the
    // probe connections that just drained and dropped, which would discard the
    // very head the range request is about to ask for.
    std::lock_guard lock(mutex_);
    rangeRequested_ = true;
}

void DlnaStreamSession::Abort() noexcept {
    aborted_.store(true, std::memory_order_release);
    dataReady_.notify_all();
    spaceReady_.notify_all();
}

struct DlnaStreamServer::State final {
    std::atomic<bool> stopping{false};
    std::atomic<SOCKET> listenSocket{INVALID_SOCKET};
    std::wstring bindIp;
    std::uint16_t port{};
    std::thread acceptThread;
    mutable std::mutex sessionsMutex;
    std::map<std::wstring, std::shared_ptr<DlnaStreamSession>> sessions;
    // Live-mode aliases (see SetAliasSession). Guarded by sessionsMutex.
    std::map<std::wstring, std::shared_ptr<DlnaStreamSession>> aliases;

    struct Artwork final {
        std::string path;
        std::wstring mime;
        std::vector<BYTE> bytes;
    };
    // FIFO retention is separate from sessions: late cover GETs remain valid
    // after RemoveSession. Readers hold a shared immutable asset after unlock.
    std::mutex artworkMutex;
    std::deque<std::shared_ptr<const Artwork>> artwork;
    std::size_t artworkBytes{};

    void ClientThread(SOCKET client) noexcept;
};

std::vector<BYTE> DlnaStreamServer::WavHeader(const PcmFormat& format,
                                             std::uint64_t totalBytes,
                                             const std::vector<BYTE>& wavMetadata) {
    if (!wavMetadata.empty() && !metadata::IsWavId3Chunk(wavMetadata)) {
        throw std::invalid_argument("invalid WAV ID3 chunk");
    }
    const std::uint64_t prefixBytes = DlnaStreamSession::kWavHeaderBytes + wavMetadata.size();
    if (totalBytes < prefixBytes || totalBytes - 8 > std::numeric_limits<std::uint32_t>::max()) {
        throw std::length_error("WAV entity exceeds RIFF 32-bit size");
    }
    std::vector<BYTE> header;
    header.reserve(static_cast<std::size_t>(prefixBytes));
    const std::uint16_t channels = std::max<std::uint16_t>(1, format.channels);
    const std::uint16_t containerBytes =
        static_cast<std::uint16_t>(format.containerBits / 8u);
    const std::uint16_t blockAlign = static_cast<std::uint16_t>(channels * containerBytes);
    // The RIFF and data sizes must agree with the Content-Length the response
    // declares. Renderers parse the actual data offset (including ID3), so the
    // prefix, RIFF length, data length, and HTTP entity must agree exactly.
    const auto dataBytes = static_cast<std::uint32_t>(totalBytes - prefixBytes);
    header.insert(header.end(), {'R', 'I', 'F', 'F'});
    WriteLE32(header, static_cast<std::uint32_t>(totalBytes - 8));
    header.insert(header.end(), {'W', 'A', 'V', 'E'});
    header.insert(header.end(), {'f', 'm', 't', ' '});
    WriteLE32(header, 16);
    WriteLE16(header, 1); // PCM
    WriteLE16(header, channels);
    WriteLE32(header, format.sampleRate);
    WriteLE32(header, format.sampleRate * blockAlign);
    WriteLE16(header, blockAlign);
    WriteLE16(header, format.containerBits);
    header.insert(header.end(), wavMetadata.begin(), wavMetadata.end());
    header.insert(header.end(), {'d', 'a', 't', 'a'});
    WriteLE32(header, dataBytes);
    return header;
}

std::wstring DlnaStreamServer::ContentType(const PcmFormat& format,
                                           DlnaStreamShape shape) {
    (void)format;
    // Must agree with the protocolInfo in the DIDL. Renderers advertise and
    // accept the "x-" spelling of FLAC; the registered audio/flac is dropped.
    // The live FLAC stream carries the same framing, so it shares the MIME.
    return shape == DlnaStreamShape::WavFile ? L"audio/wav" : L"audio/x-flac";
}

bool DlnaStreamServer::Start(const std::wstring& bindAddress, std::uint16_t& port,
                            std::wstring& error) noexcept {
    Stop();
    if (!EnsureWinsock()) {
        error = L"Winsock initialization failed";
        return false;
    }
    if (bindAddress.empty()) {
        error = L"bind address is empty";
        return false;
    }
    in_addr address{};
    const std::string narrowAddress = Narrow(bindAddress);
    if (narrowAddress.empty() || inet_pton(AF_INET, narrowAddress.c_str(), &address) != 1) {
        error = L"bind address is not IPv4";
        return false;
    }
    const SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (socket == INVALID_SOCKET) {
        error = L"socket creation failed";
        return false;
    }
    sockaddr_in endpoint{};
    endpoint.sin_family = AF_INET;
    endpoint.sin_addr = address;
    endpoint.sin_port = htons(port);
    if (bind(socket, reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == SOCKET_ERROR) {
        closesocket(socket);
        error = L"bind failed on " + bindAddress;
        return false;
    }
    if (listen(socket, 8) == SOCKET_ERROR) {
        closesocket(socket);
        error = L"listen failed";
        return false;
    }
    sockaddr_in actual{};
    int actualSize = sizeof(actual);
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&actual), &actualSize) != 0) {
        closesocket(socket);
        error = L"getsockname failed";
        return false;
    }
    auto state = std::make_shared<State>();
    state->listenSocket.store(socket, std::memory_order_release);
    state->bindIp = bindAddress;
    state->port = ntohs(actual.sin_port);
    state->acceptThread = std::thread([state] {
        while (!state->stopping.load(std::memory_order_acquire)) {
            const SOCKET listenSocket = state->listenSocket.load(std::memory_order_acquire);
            if (listenSocket == INVALID_SOCKET) break;
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listenSocket, &readSet);
            timeval timeout{};
            timeout.tv_usec = 200000;
            const int selected = select(
                static_cast<int>(static_cast<std::intptr_t>(listenSocket) + 1),
                &readSet, nullptr, nullptr, &timeout);
            if (selected <= 0) continue;
            const SOCKET client = accept(listenSocket, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            std::thread([state, client] {
                state->ClientThread(client);
            }).detach();
        }
    });
    // Publish only after the accept thread is owned, so Stop never observes a
    // partially initialized State. Start calls themselves remain serialized.
    state_.store(state, std::memory_order_release);
    port = state->port;
    return true;
}

void DlnaStreamServer::Stop() noexcept {
    auto state = state_.exchange(nullptr, std::memory_order_acq_rel);
    if (!state) return;
    state->stopping.store(true, std::memory_order_release);
    const auto socket = state->listenSocket.exchange(INVALID_SOCKET,
                                                     std::memory_order_acq_rel);
    if (socket != INVALID_SOCKET) {
        shutdown(socket, SD_BOTH);
        closesocket(socket);
    }
    {
        std::lock_guard lock(state->sessionsMutex);
        for (auto& entry : state->sessions) {
            if (entry.second) entry.second->Abort();
        }
        state->sessions.clear();
        state->aliases.clear();
    }
    {
        std::lock_guard lock(state->artworkMutex);
        state->artwork.clear();
        state->artworkBytes = 0;
    }
    if (state->acceptThread.joinable()) state->acceptThread.join();
}

bool DlnaStreamServer::Running() const noexcept {
    const auto state = state_.load(std::memory_order_acquire);
    return state && !state->stopping.load(std::memory_order_acquire) &&
        state->listenSocket.load(std::memory_order_acquire) != INVALID_SOCKET;
}

std::wstring DlnaStreamServer::BaseUrl() const {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state) return {};
    return L"http://" + state->bindIp + L":" + std::to_wstring(state->port);
}

std::wstring DlnaStreamServer::AddArtwork(const std::vector<BYTE>& bytes,
                                          const std::wstring& mime) {
    (void)mime; // Untrusted hint. Only the actual signature selects Content-Type.
    if (bytes.empty() || bytes.size() > kMaxArtworkBytes) return {};
    const auto* contentType = ArtworkContentType(bytes);
    if (!contentType) return {};
    const auto state = state_.load(std::memory_order_acquire);
    if (!state || state->stopping.load(std::memory_order_acquire)) return {};
    try {
        auto asset = std::make_shared<State::Artwork>();
        asset->path = NewArtworkPath();
        if (asset->path.empty()) return {};
        asset->mime = contentType;
        asset->bytes = bytes;
        const std::wstring url = L"http://" + state->bindIp + L":" +
            std::to_wstring(state->port) +
            std::wstring(asset->path.begin(), asset->path.end());
        std::lock_guard lock(state->artworkMutex);
        if (state->stopping.load(std::memory_order_acquire)) return {};
        for (const auto& existing : state->artwork) {
            if (existing->path == asset->path) return {};
        }
        // Push first: an allocation failure must not evict a usable cover.
        state->artwork.push_back(asset);
        state->artworkBytes += asset->bytes.size();
        while (state->artwork.size() > kMaxArtworkCount ||
               state->artworkBytes > kMaxArtworkCacheBytes) {
            state->artworkBytes -= state->artwork.front()->bytes.size();
            state->artwork.pop_front();
        }
        return url;
    } catch (...) {
        return {};
    }
}

void DlnaStreamServer::AddSession(const std::shared_ptr<DlnaStreamSession>& session) {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state || !session) return;
    std::lock_guard lock(state->sessionsMutex);
    if (!state->stopping.load(std::memory_order_acquire)) {
        state->sessions[session->Token()] = session;
    }
}

void DlnaStreamServer::RemoveSession(const std::wstring& token) {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state) return;
    std::shared_ptr<DlnaStreamSession> removed;
    {
        std::lock_guard lock(state->sessionsMutex);
        const auto found = state->sessions.find(token);
        if (found != state->sessions.end()) {
            removed = found->second;
            state->sessions.erase(found);
        }
    }
    if (removed) removed->Abort();
}

void DlnaStreamServer::SetAliasSession(const std::wstring& alias,
                                        const std::shared_ptr<DlnaStreamSession>& session) {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state || alias.empty() || !session) return;
    std::lock_guard lock(state->sessionsMutex);
    if (!state->stopping.load(std::memory_order_acquire)) {
        state->aliases[alias] = session;
    }
}

void DlnaStreamServer::RemoveAlias(const std::wstring& alias) {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state) return;
    std::lock_guard lock(state->sessionsMutex);
    state->aliases.erase(alias);
}

std::uint64_t DlnaStreamServer::BytesServed() const noexcept {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state) return 0;
    std::lock_guard lock(state->sessionsMutex);
    std::uint64_t total = 0;
    for (const auto& entry : state->sessions) total += entry.second->BytesServed();
    return total;
}

std::shared_ptr<DlnaStreamSession> DlnaStreamServer::FindSession(
    const std::wstring& token) const {
    const auto state = state_.load(std::memory_order_acquire);
    if (!state) return {};
    std::lock_guard lock(state->sessionsMutex);
    const auto found = state->sessions.find(token);
    if (found != state->sessions.end()) return found->second;
    // Live mode: the advertised token is an alias, not the session's own GUID.
    const auto alias = state->aliases.find(token);
    return alias == state->aliases.end() ? nullptr : alias->second;
}

void DlnaStreamServer::State::ClientThread(SOCKET client) noexcept {
    // The producer deliberately runs above normal; the thread that actually
    // pushes bytes to the renderer deserves the same treatment, otherwise a
    // busy neighbour can delay send() even though the ring has data ready.
    (void)SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // A renderer that stops reading must not hold the producer hostage: the
    // live ring back-pressures the PCM queue, and a wedged send can stall the
    // runtime's end-of-stream drain. Bound every send.
    {
        DWORD sendTimeoutMs = 15000;
        (void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                         reinterpret_cast<const char*>(&sendTimeoutMs),
                         sizeof(sendTimeoutMs));
    }
    // Socket tuning is a bitmask read from am-exclusive.ini [dlna].
    // Default 0 (disabled). Reading here on each incoming connection
    // only needs a track change, not an Apple Music restart, which is what
    // makes bit-by-bit A/B testing practical.
    int socketTuning = 0;
    {
        wchar_t publicPath[MAX_PATH]{};
        const DWORD length = GetEnvironmentVariableW(L"PUBLIC", publicPath, MAX_PATH);
        if (length != 0 && length < MAX_PATH) {
            const std::wstring ini = std::wstring(publicPath) +
                L"\\AMExclusive\\am-exclusive.ini";
            socketTuning = GetPrivateProfileIntW(L"dlna", L"socket_tuning", 0, ini.c_str());
        }
    }
    if ((socketTuning & 1) != 0) {
        int enabled = 1;
        (void)setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                         reinterpret_cast<const char*>(&enabled), sizeof(enabled));
    }
    if ((socketTuning & 4) != 0) {
        int dscp = 0xB8; // DSCP EF (46) << 2
        (void)setsockopt(client, IPPROTO_IP, IP_TOS,
                         reinterpret_cast<const char*>(&dscp), sizeof(dscp));
    }
    DWORD receiveTimeoutMs = 5000;
    (void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&receiveTimeoutMs),
                     sizeof(receiveTimeoutMs));
    const auto emptyResponse = [client](const char* status, bool allow = false) {
        std::string response = std::string("HTTP/1.1 ") + status +
            "\r\nContent-Length: 0\r\nConnection: close\r\n";
        if (allow) response += "Allow: GET, HEAD\r\n";
        response += "\r\n";
        (void)SendAll(client, response.data(), response.size());
        closesocket(client);
    };
    std::string request;
    char buffer[512]{};
    while (request.size() < kMaxHttpHeaderBytes) {
        const int available = static_cast<int>(std::min<std::size_t>(
            sizeof(buffer), kMaxHttpHeaderBytes - request.size()));
        const int received = recv(client, buffer, available, 0);
        if (received <= 0) break;
        request.append(buffer, static_cast<std::size_t>(received));
        if (request.find("\r\n\r\n") != std::string::npos) break;
    }
    if (request.empty()) {
        closesocket(client);
        return;
    }
    const auto lineEnd = request.find("\r\n");
    if (lineEnd == std::string::npos || request.find("\r\n\r\n") == std::string::npos) {
        emptyResponse("400 Bad Request");
        return;
    }
    const std::string requestLine = request.substr(0, lineEnd);
    const bool headRequest = requestLine.rfind("HEAD ", 0) == 0;
    const bool getRequest = requestLine.rfind("GET ", 0) == 0;
    {
        // The first line plus the headers that decide compatibility are the
        // whole story when a renderer refuses a stream. Log them verbatim.
        std::wstring text = L"http request " + std::wstring(requestLine.begin(), requestLine.end());
        const auto rangeAt = request.find("Range:");
        const auto uaAt = request.find("User-Agent:");
        const auto ctAt = request.find("Content-Type:");
        if (rangeAt != std::string::npos) {
            const auto end = request.find("\r\n", rangeAt);
            text += L" | " + std::wstring(request.begin() + rangeAt,
                                          request.begin() + (end == std::string::npos ? request.size() : end));
        }
        if (uaAt != std::string::npos) {
            const auto end = request.find("\r\n", uaAt);
            text += L" | " + std::wstring(request.begin() + uaAt,
                                          request.begin() + (end == std::string::npos ? request.size() : end));
        }
        if (ctAt != std::string::npos) {
            const auto end = request.find("\r\n", ctAt);
            text += L" | " + std::wstring(request.begin() + ctAt,
                                          request.begin() + (end == std::string::npos ? request.size() : end));
        }
        LogDlnaLine(text);
    }
    if (!headRequest && !getRequest) {
        emptyResponse("405 Method Not Allowed", true);
        return;
    }
    const auto pathStart = requestLine.find(' ') + 1;
    const auto pathEnd = requestLine.find(' ', pathStart);
    if (pathEnd == std::string::npos || pathEnd == pathStart ||
        (requestLine.substr(pathEnd + 1) != "HTTP/1.1" &&
         requestLine.substr(pathEnd + 1) != "HTTP/1.0")) {
        emptyResponse("400 Bad Request");
        return;
    }
    std::string path = requestLine.substr(pathStart, pathEnd - pathStart);
    // Origin-form only. Never interpret an absolute URL, escaped filesystem
    // path, fragment or control byte. Queries do not participate in lookup.
    if (path.front() != '/' || std::any_of(path.begin(), path.end(), [](unsigned char c) {
            return c <= 0x20 || c >= 0x7f || c == '\\' || c == '#';
        })) {
        emptyResponse("400 Bad Request");
        return;
    }
    const auto query = path.find('?');
    if (query != std::string::npos) path.resize(query);
    if (path.rfind("/artwork/", 0) == 0) {
        // Exact key match: suffixes, traversal and percent-encoded paths are
        // not decoded or accepted. In-flight copies outlive FIFO eviction.
        std::shared_ptr<const Artwork> asset;
        {
            std::lock_guard lock(artworkMutex);
            if (!stopping.load(std::memory_order_acquire)) {
                for (const auto& candidate : artwork) {
                    if (candidate->path == path) {
                        asset = candidate;
                        break;
                    }
                }
            }
        }
        if (!asset) {
            emptyResponse("404 Not Found");
            return;
        }
        std::wstring headers = L"HTTP/1.1 200 OK\r\n" + CommonHeaders();
        headers += L"Content-Type: " + asset->mime + L"\r\n";
        headers += L"Content-Length: " + std::to_wstring(asset->bytes.size()) + L"\r\n";
        headers += L"X-Content-Type-Options: nosniff\r\n";
        headers += L"Cache-Control: private, max-age=3600, immutable\r\n";
        headers += L"Connection: close\r\n\r\n";
        const auto wireHeaders = Narrow(headers);
        if (SendAll(client, wireHeaders.data(), wireHeaders.size()) && !headRequest) {
            (void)SendAll(client, asset->bytes.data(), asset->bytes.size());
        }
        closesocket(client);
        return;
    }
    if (path.rfind("/ame/", 0) != 0) {
        emptyResponse("404 Not Found");
        return;
    }
    const std::size_t tokenStart = 5;
    const auto tokenEnd = path.find_first_of("/.?", tokenStart);
    const std::string tokenBytes = path.substr(tokenStart, tokenEnd - tokenStart);
    const std::wstring token(tokenBytes.begin(), tokenBytes.end());

    std::shared_ptr<DlnaStreamSession> session;
    {
        std::lock_guard lock(sessionsMutex);
        const auto found = sessions.find(token);
        if (found != sessions.end()) {
            session = found->second;
        } else {
            // Live mode: the advertised token is an alias that points at the
            // session that should be pulled right now.
            const auto alias = aliases.find(token);
            if (alias != aliases.end()) session = alias->second;
        }
    }
    if (!session) {
        // The renderer asked for a token this process no longer owns. Usually a
        // stale URL from a previous stream, or a token truncated by the
        // renderer, so the exact token matters for diagnosis.
        LogDlnaLine(L"http 410 unknown token=" + token +
                    L" path=" + std::wstring(path.begin(), path.end()));
        // A renderer that lost its stream retries the stale URL in a tight
        // loop: one measured session produced 661 requests for a single token,
        // all the same "Range: bytes=...-" resume attempt. Answering instantly
        // turns that into a connection storm, and on AURALiC hardware it has
        // been enough to reboot the device (SSDP silence for 2-4 minutes right
        // after such a burst). Answer slowly and advertise a retry delay so a
        // well-behaved client backs off instead of hammering us.
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        const char* response =
            "HTTP/1.1 410 Gone\r\n"
            "Retry-After: 10\r\n"
            "Content-Length: 0\r\n"
            "Connection: close\r\n\r\n";
        (void)SendAll(client, response, std::strlen(response));
        closesocket(client);
        return;
    }

    const std::wstring contentType = session->Mime().empty()
        ? DlnaStreamServer::ContentType(session->Format(), session->Shape())
        : session->Mime();

    // Bit 2 (512 KB SO_SNDBUF) was removed for good: at 44.1 kHz it made a VEGA
    // G2.2 reset the 206 connection after ~500 KB. Sending is left to the
    // TCP window, which is the backpressure the renderer expects.

    // ---------------------------------------------------------------------
    // Live shape: FLAC served close-delimited. Neither Content-Length nor
    // Transfer-Encoding is written; the response body ends when this side
    // shuts the socket down after the producer seals the session (end of
    // track). A clean FIN is the renderer's end-of-item signal, which is
    // exactly what lets an OpenHome playlist auto-advance across a stable
    // per-session URL. This is the framing UPnP AV prescribes for
    // asynchronous pull (AVArchitecture:1 4.2) and the one foo_out_upnp /
    // AirConnect prefer for realtime PCM. A Range request on a live body is a
    // request to resume at the live edge, not a request for a finite entity.
    // ---------------------------------------------------------------------
    if (session->Shape() == DlnaStreamShape::FlacLive) {
        // Manual decimal parse: no exceptions may escape this noexcept path.
        std::uint64_t requested = 0;
        bool hasRange = false;
        const auto rangeAt = request.find("Range:");
        if (rangeAt != std::string::npos) {
            const auto bytesAt = request.find("bytes=", rangeAt);
            if (bytesAt != std::string::npos) {
                std::size_t i = bytesAt + 6;
                bool any = false;
                while (i < request.size() && request[i] >= '0' && request[i] <= '9') {
                    requested = requested * 10 +
                                static_cast<std::uint64_t>(request[i] - '0');
                    ++i;
                    any = true;
                }
                hasRange = any;
            }
        }
        std::wstring statusW = L"200 OK";
        std::wstring contentRangeW;
        std::uint64_t serveFrom = 0;
        if (hasRange) {
            const auto produced = session->ProducedBytes();
            const auto oldest = session->OldestByte();
            // Align to a FLAC frame start unless the request is exactly at the
            // live edge (where the next frame will begin).
            const auto aligned = requested == produced
                ? requested : session->FrameStartAtOrBefore(requested);
            if (requested < oldest || aligned < oldest) {
                // Never announce a total length: `bytes */<extent>` tells the
                // renderer the resource is finished, which is precisely the
                // bug that made it give up. `bytes */*` says only "unknown".
                const std::string response = "HTTP/1.1 416 Range Not Satisfiable\r\n"
                    "Content-Range: bytes */*\r\n"
                    "Content-Length: 0\r\n"
                    "Connection: close\r\n\r\n";
                LogDlnaLine(L"http 416-live-range token=" + token +
                            L" requested=" + std::to_wstring(requested) +
                            L" oldest=" + std::to_wstring(oldest));
                (void)SendAll(client, response.data(), response.size());
                closesocket(client);
                return;
            }
            serveFrom = aligned;
            statusW = L"206 Partial Content";
            contentRangeW = L"Content-Range: bytes " +
                            std::to_wstring(serveFrom) + L"-/*\r\n";
            LogDlnaLine(L"http 206-live-resume token=" + token +
                        L" requested=" + std::to_wstring(requested) +
                        L" from=" + std::to_wstring(serveFrom) +
                        L" produced=" + std::to_wstring(produced));
        }
        std::wstring headerW = L"HTTP/1.1 " + statusW + L"\r\n";
        headerW += L"Content-Type: " + contentType + L"\r\n";
        headerW += CommonHeaders();
        headerW += L"transferMode.dlna.org: Streaming\r\n";
        headerW += L"contentFeatures.dlna.org: " + session->ContentFeatures() + L"\r\n";
        headerW += contentRangeW;
        headerW += L"Connection: close\r\n\r\n";
        const std::string header = Narrow(headerW);
        LogDlnaLine(L"http live token=" + token + L" status=" + statusW +
                    L" type=" + contentType +
                    L" session=" + session->Token().substr(0, 8));
        if (!SendAll(client, header.data(), header.size())) {
            closesocket(client);
            return;
        }
        if (headRequest) {
            closesocket(client);
            return;
        }
        // Register exactly ONE reader for this connection. A plain GET joins
        // at the oldest retained byte; a Range resume attaches at the aligned
        // offset and waits for new bytes when it is at the live edge.
        std::optional<DlnaStreamSession::Reader> reader;
        if (hasRange) {
            bool reachable = false;
            auto resumed = session->NewLiveReaderAt(serveFrom, reachable);
            if (!reachable) {
                closesocket(client);
                return;
            }
            reader.emplace(std::move(resumed));
        } else {
            reader.emplace(session->NewLiveReader());
        }
        std::uint64_t bytesSent = 0;
        std::uint64_t chunksSent = 0;
        const std::uint64_t streamStartTick = GetTickCount64();
        // Same 1.0x pacing as the file shape: the renderer must not be able
        // to download a live stream "ahead" faster than it plays.
        const std::uint64_t pacedBytesPerSecond =
            static_cast<std::uint64_t>(session->Format().sampleRate) *
            session->Format().channels * (session->Format().containerBits / 8u);
        std::uint64_t firstChunkAt = 0;
        std::vector<BYTE> body(kSendChunkBytes);
        bool endedByStream = false;
        while (!stopping.load(std::memory_order_acquire)) {
            std::size_t written = 0;
            bool eos = false;
            if (!reader->Read(body.data(), body.size(), written, eos, 500)) {
                if (session->Aborted()) break;
                if (eos) {
                    endedByStream = true;
                    break;
                }
                continue;
            }
            if (written == 0) {
                // Reader::Read returns true with written == 0 when the ring is
                // drained AND the producer already sealed the stream (the file
                // shape parks on this on purpose). Live must close here - the
                // clean EOF is the end-of-item signal.
                if (eos) {
                    endedByStream = true;
                    break;
                }
                continue;
            }
            {
                if (!SendAll(client, body.data(), written)) {
                    const int wsa = WSAGetLastError();
                    LogDlnaLine(L"http send failed token=" + token + L" afterBytes=" +
                                std::to_wstring(bytesSent) + L" wsa=" +
                                std::to_wstring(wsa));
                    break;
                }
                if (firstChunkAt == 0) {
                    firstChunkAt = GetTickCount64();
                    // Stream-header diagnostics: a connection that starts on a
                    // FLAC frame sync (0xFFF8) instead of "fLaC" attached to a
                    // ring whose head had already advanced.
                    // Manual hex: swprintf's size/count overload has bitten
                    // us with a fast-fail on some CRT builds.
                    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
                    wchar_t hex[9]{};
                    for (int nibble = 0; nibble < 4; ++nibble) {
                        hex[nibble * 2] = kHex[(body[nibble] >> 4) & 0xF];
                        hex[nibble * 2 + 1] = kHex[body[nibble] & 0xF];
                    }
                    LogDlnaLine(L"http live first-bytes=" + std::wstring(hex) +
                                L" token=" + token + L" session=" +
                                session->Token().substr(0, 8));
                }
                bytesSent += written;
                ++chunksSent;
                const auto elapsedMs = GetTickCount64() - streamStartTick;
                // Hydration burst: allow initial 1.0 second at wire speed to hydrate
                // renderer DAC FIFO before clamping to 1.0x real time playback rate.
                const auto allowedBytes =
                    elapsedMs * pacedBytesPerSecond / 1000u + pacedBytesPerSecond;
                if (bytesSent > allowedBytes) {
                    const auto behindMs =
                        (bytesSent - allowedBytes) * 1000u / pacedBytesPerSecond;
                    Sleep(static_cast<DWORD>(std::min<std::uint64_t>(behindMs, 500u)));
                }
            }
        }
        if (endedByStream && !session->Aborted()) {
            // Half-close: the renderer sees a clean EOF, which the OpenHome
            // playlist treats as "item finished" and advances to the queued
            // next item (same URL, now aliased to the next session).
            (void)shutdown(client, SD_SEND);
        }
        LogDlnaLine(L"http stream closed token=" + token + L" bytes=" +
                    std::to_wstring(bytesSent) + L" firstChunkMs=" +
                    std::to_wstring(firstChunkAt ? firstChunkAt - streamStartTick : 0) +
                    L" reason=" + (session->Aborted() ? L"abort" :
                                    endedByStream ? L"eos" : L"client"));
        closesocket(client);
        return;
    }

    // ---------------------------------------------------------------------
    // File-shaped response: WAV with a declared total length and byte ranges.
    //
    // AURALiC-class renderers (LightningPlayer) do not accept an unbounded
    // body. Measured against a VEGA G2.2: a chunked, length-less WAV is read
    // for a few tens of KB and dropped ("unsupported format"), while the same
    // bytes served with Content-Length are fetched once as a probe and then
    // re-requested at the parsed data offset -- after any RIFF metadata
    // -- and played in real time as it arrives. The total therefore has to be
    // declared up front even though the producer is still generating it.
    // ---------------------------------------------------------------------
    // Only the file shape declares a length. FLAC and the live WAV shape are
    // deliberately unbounded and answer with a chunked body instead.
    const bool fileShape =
        (session->Shape() == DlnaStreamShape::WavFile ||
         session->Shape() == DlnaStreamShape::FlacFile) &&
        session->TotalBytes() > 0;
    if (fileShape) {
        const std::uint64_t totalBytes = session->TotalBytes();
        std::uint64_t startAbs = 0;
        std::uint64_t endAbs = totalBytes - 1;
        bool hasRange = false;
        if (!ParseFileRange(request, totalBytes, startAbs, endAbs, hasRange)) {
            const auto response = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" +
                std::to_string(totalBytes) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)SendAll(client, response.data(), response.size());
            closesocket(client);
            return;
        }
        // Attach before writing the response: an offset the ring has already
        // reclaimed has to become a 416, and that is only possible while the
        // status line is still ours to choose.
        const auto prefixBytes = session->HeaderBytes();
        const bool needsPayload = endAbs >= prefixBytes;
        std::optional<DlnaStreamSession::Reader> reader;
        bool reachable = !needsPayload;
        if (needsPayload) {
            if (hasRange && !headRequest) session->MarkRangeRequested();
            reader.emplace(session->NewReaderAt(startAbs, reachable));
        }
        if (!reachable) {
            const auto response = "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */" +
                std::to_string(totalBytes) + "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            (void)SendAll(client, response.data(), response.size());
            closesocket(client);
            return;
        }
        const std::uint64_t length = endAbs - startAbs + 1;
        std::wstring headerW = hasRange ? L"HTTP/1.1 206 Partial Content\r\n"
                                        : L"HTTP/1.1 200 OK\r\n";
        headerW += L"Content-Type: " + contentType + L"\r\n";
        headerW += L"Content-Length: " + std::to_wstring(length) + L"\r\n";
        if (hasRange) {
            headerW += L"Content-Range: bytes " + std::to_wstring(startAbs) + L"-" +
                std::to_wstring(endAbs) + L"/" + std::to_wstring(totalBytes) + L"\r\n";
        }
        headerW += L"Accept-Ranges: bytes\r\n";
        headerW += CommonHeaders();
        headerW += L"transferMode.dlna.org: Streaming\r\n";
        headerW += L"contentFeatures.dlna.org: " + session->ContentFeatures() + L"\r\n";
        headerW += L"Connection: close\r\n\r\n";
        const std::string header = Narrow(headerW);
        LogDlnaLine(L"http " + std::wstring(hasRange ? L"206" : L"200") + L" token=" + token +
                    L" type=" + contentType + L" range=" + std::to_wstring(startAbs) + L"-" +
                    std::to_wstring(endAbs) + L"/" + std::to_wstring(totalBytes));
        if (!SendAll(client, header.data(), header.size())) {
            closesocket(client);
            return;
        }
        if (headRequest) {
            closesocket(client);
            return;
        }
        std::uint64_t position = startAbs;
        const bool androidPull = startAbs <= prefixBytes && endAbs == totalBytes - 1 &&
            request.find("User-Agent: stagefright/") != std::string::npos && session->BeginAndroidPull();
        std::uint64_t remaining = length;
        std::uint64_t bytesSent = 0;
        std::uint64_t chunksSent = 0;
        const std::uint64_t streamStartTick = GetTickCount64();
        // Keep one continuous byte cursor. Android can fill its initial media
        // buffer from real PCM, including an already queued successor. Neither
        // probes nor later resume requests receive another startup allowance.
        const std::uint64_t pacedBytesPerSecond = androidPull && session->AndroidByteRate() ?
            session->AndroidByteRate() :
            static_cast<std::uint64_t>(session->Format().sampleRate) *
            session->Format().channels * (session->Format().containerBits / 8u);
        std::uint64_t firstChunkAt = 0;
        // Keep the initial burst, then send small, regular portions. A full
        // 64 KiB followed by sleep used to leave 372 ms gaps at 44.1/16.
        const auto sendQuantum = std::clamp<std::uint64_t>(
            pacedBytesPerSecond / 25u, 4096u, kSendChunkBytes);
        const auto initialBytes = androidPull
            ? pacedBytesPerSecond * session->AndroidStartupWindowMs() / 1000u
            : pacedBytesPerSecond;
        bool startupLogged = false;
        std::uint64_t prefixSent = 0;
        if (position < prefixBytes) {
            const auto& wavHeader = session->WavPrefix();
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(
                prefixBytes - position, remaining));
            if (!SendAll(client, wavHeader.data() + static_cast<std::size_t>(position), take)) {
                closesocket(client);
                return;
            }
            position += take;
            remaining -= take;
            bytesSent += take;
            prefixSent = take;
            ++chunksSent;
            firstChunkAt = GetTickCount64();
        }
        std::vector<BYTE> body(kSendChunkBytes);
        bool endedByStream = false;
        while (!stopping.load(std::memory_order_acquire)) {
            if (remaining == 0) break;
            std::size_t written = 0;
            bool eos = false;
            const auto limit = bytesSent - prefixSent < initialBytes
                ? body.size() : sendQuantum;
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(limit, remaining));
            if (!reader->Read(body.data(), want, written, eos, 500) || (!written && eos)) {
                if (session->Aborted()) break;
                if (eos) {
                    // End of track before the declared length. The renderer has
                    // already been told how long the entity is, so the honest
                    // move is to stop feeding it and leave the socket alone:
                    // the next track arrives as a new URL and replaces this
                    // one. Closing here would surface as a network error.
                    // Park politely: without this pause the loop spins at
                    // 100% CPU until the runtime closes the sink.
                    endedByStream = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }
                continue;
            }
            if (written != 0) {
                if (!SendAll(client, body.data(), written)) {
                    const int wsa = WSAGetLastError();
                    LogDlnaLine(L"http send failed token=" + token + L" afterBytes=" +
                                std::to_wstring(bytesSent) + L" wsa=" +
                                std::to_wstring(wsa));
                    break;
                }
                if (firstChunkAt == 0) firstChunkAt = GetTickCount64();
                position += written;
                session->NotePayloadSent(position - prefixBytes - written, position - prefixBytes);
                remaining -= written;
                bytesSent += written;
                ++chunksSent;
                const auto elapsedMs = GetTickCount64() - streamStartTick;
                auto allowedBytes =
                    elapsedMs * pacedBytesPerSecond / 1000u + initialBytes;
                const auto payloadSent = bytesSent - prefixSent;
                if (androidPull && (session->AndroidReadyTick() || elapsedMs < 2500)) {
                    session->NoteAndroidProgress(payloadSent, pacedBytesPerSecond);
                }
                if (androidPull && session->AndroidReadyTick()) {
                    // The pump's normal catch-up loop refills any allowance
                    // left here. Retire startup credit gradually, then keep
                    // a fixed lead from the first five seconds delivered.
                    const auto now = GetTickCount64();
                    const auto anchor = session->AndroidReadyTick();
                    const auto sinceReady = now > anchor ? now - anchor : 0;
                    const auto creditMs = std::min<std::uint64_t>(session->AndroidStartupWindowMs(),
                        5200ull - std::min<std::uint64_t>(sinceReady / 5, 2900));
                    allowedBytes = (sinceReady + creditMs) * pacedBytesPerSecond / 1000;
                }
                if (androidPull && !startupLogged && payloadSent >= pacedBytesPerSecond * 5u) {
                    startupLogged = true;
                    LogDlnaLine(L"android first5sSentMs=" + std::to_wstring(elapsedMs) + L" token=" + token);
                }
                if (payloadSent > allowedBytes) {
                    const auto behindMs =
                        (payloadSent - allowedBytes) * 1000u / pacedBytesPerSecond;
                    Sleep(static_cast<DWORD>(std::min<std::uint64_t>(behindMs, 500u)));
                }
            }
        }
        if (remaining == 0 && endAbs == totalBytes - 1 && !session->Aborted() &&
            session->SentThrough(totalBytes - prefixBytes)) {
            // The renderer now holds the complete declared track. This is the
            // signal the sink's auto-advance waits for before rolling over to
            // the next track's session.
            session->MarkDelivered();
        }
        LogDlnaLine(L"http stream closed token=" + token + L" bytes=" +
                    std::to_wstring(bytesSent) + L" firstChunkMs=" +
                    std::to_wstring(firstChunkAt ? firstChunkAt - streamStartTick : 0) +
                    L" reason=" + (session->Aborted() ? L"abort" :
                                    endedByStream ? L"eos" :
                                    remaining == 0 ? L"complete" : L"client"));
        closesocket(client);
        return;
    }
    // Only file shapes exist, so a request that matched neither is
    // malformed; close instead of falling through.
    closesocket(client);
}

DlnaStreamServer::~DlnaStreamServer() {
    Stop();
}

} // namespace ammod::audio_v2
