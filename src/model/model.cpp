#include <divisi/model.hpp>
#include <divisi/catalog.hpp>
#include <divisi/timeline_clock.hpp>

#include "device_compatibility.hpp"
#include "entity_fields.hpp"

#include <nlohmann/json.hpp>
#include <array>
#include <charconv>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace divisi {
namespace {

using Wide = __int128_t;
using UWide = __uint128_t;
namespace wire = detail::wire_fields;
constexpr std::string_view kExternalDeviceField[]{"external"};

UWide magnitude(std::int64_t value) noexcept {
    if (value >= 0) return static_cast<UWide>(value);
    return static_cast<UWide>(-(static_cast<Wide>(value)));
}

std::int64_t checkedInt64(Wide value) {
    if (value < static_cast<Wide>(std::numeric_limits<std::int64_t>::min()) ||
        value > static_cast<Wide>(std::numeric_limits<std::int64_t>::max())) {
        throw std::overflow_error("MusicalTime arithmetic exceeds int64 range");
    }
    return static_cast<std::int64_t>(value);
}

UWide gcdWide(UWide a, UWide b) noexcept {
    while (b != 0) {
        const UWide remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}
bool validTime(const MusicalTime& time) noexcept {
    if (time.denominator <= 0) return false;
    return gcdWide(magnitude(time.numerator), static_cast<UWide>(time.denominator)) == 1;
}

bool validId(std::string_view id) noexcept {
    return !id.empty() && id.find('/') == std::string_view::npos;
}
bool validTrackKind(TrackKind kind) noexcept {
    switch (kind) {
    case TrackKind::instrument:
    case TrackKind::audio:
    case TrackKind::bus:
    case TrackKind::master:
    case TrackKind::reference:
        return true;
    }
    return false;
}

bool validClipTimebase(ClipTimebase timebase) noexcept {
    return timebase == ClipTimebase::musical || timebase == ClipTimebase::absolute;
}
bool validMidiControlKind(MidiControlKind kind) noexcept {
    return kind == MidiControlKind::controlChange || kind == MidiControlKind::pitchBend;
}

bool finite(double value) noexcept { return std::isfinite(value); }

void issue(ValidationResult& result, std::string path, std::string code, std::string message) {
    result.issues.push_back({std::move(path), std::move(code), std::move(message)});
}

void checkId(ValidationResult& result,
             std::unordered_map<std::string, std::string>& ids,
             std::string_view id,
             std::string path) {
    if (!validId(id)) {
        issue(result, std::move(path), "invalid_id", "ID must be non-empty and must not contain '/'");
        return;
    }
    const auto [it, inserted] = ids.emplace(std::string(id), path);
    if (!inserted) {
        issue(result, std::move(path), "duplicate_id", "ID is already used at " + it->second);
    }
}

void checkTime(ValidationResult& result, const MusicalTime& time, const std::string& path,
               bool allowNegative = false) {
    if (!validTime(time)) {
        issue(result, path, "invalid_time", "time must be a normalized rational with a positive denominator");
    } else if (!allowNegative && time.numerator < 0) {
        issue(result, path, "negative_time", "musical positions and durations cannot be negative");
    }
}

void checkExtensions(ValidationResult& result, const JsonExtensions& extensions,
                     const std::string& path,
                     std::span<const std::string_view> knownFields,
                     std::span<const std::string_view> additionalKnownFields = {}) {
    for (const auto& [key, value] : extensions.rawValues) {
        if (key.empty()) {
            issue(result, path, "invalid_extension_key", "extension property names cannot be empty");
            continue;
        }
        if (wire::contains(knownFields, key) || wire::contains(additionalKnownFields, key)) {
            issue(result, path + "." + key, "extension_field_collision",
                  "extension property collides with a known property");
        }
        try {
            const auto parsed = nlohmann::json::parse(value);
            (void)parsed;
        } catch (const std::exception& error) {
            issue(result, path + "." + key, "invalid_extension_json", error.what());
        }
    }
}

void checkAddress(ValidationResult& result, const ParameterAddress& address,
                  const std::string& path) {
    if (!validId(address.deviceId)) {
        issue(result, path + ".deviceId", "invalid_address", "parameter device ID must be non-empty and slash-free");
    }
    if (address.key.empty() || address.key.find('/') != std::string::npos) {
        issue(result, path + ".key", "invalid_address", "parameter key must be non-empty and slash-free");
    }
}

std::string canonicalSeconds(long double seconds) {
    std::array<char, 256> buffer{};
    const auto result = std::to_chars(
        buffer.data(), buffer.data() + buffer.size(), seconds,
        std::chars_format::general, std::numeric_limits<long double>::max_digits10);
    if (result.ec != std::errc{}) throw std::overflow_error("cannot serialize musical anchor seconds");
    return {buffer.data(), result.ptr};
}

long double parseCanonicalSeconds(std::string_view text) {
    if (text.empty()) throw std::invalid_argument("musical anchor seconds are empty");
    long double seconds = 0.0L;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), seconds,
                                        std::chars_format::general);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        !std::isfinite(seconds) || seconds < 0.0L || canonicalSeconds(seconds) != text) {
        throw std::invalid_argument("musical anchor seconds must be canonical locale-free decimal");
    }
    return seconds;
}

bool validSha256(std::string_view hash) noexcept {
    return hash.size() == 64 && std::all_of(hash.begin(), hash.end(), [](char value) {
        return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
    });
}

std::vector<PlaybackWindow> mergeWindows(std::vector<PlaybackWindow> windows) {
    std::sort(windows.begin(), windows.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.startFrame < rhs.startFrame ||
               (lhs.startFrame == rhs.startFrame && lhs.endFrame < rhs.endFrame);
    });
    std::vector<PlaybackWindow> merged;
    merged.reserve(windows.size());
    for (const auto& window : windows) {
        if (window.endFrame <= window.startFrame) {
            throw std::invalid_argument("playback mask window must be a non-empty [start,end) interval");
        }
        if (!merged.empty() && window.startFrame <= merged.back().endFrame) {
            merged.back().endFrame = std::max(merged.back().endFrame, window.endFrame);
        } else {
            merged.push_back(window);
        }
    }
    return merged;
}
} // namespace

MusicalTime::MusicalTime(std::int64_t n, std::int64_t d) {
    if (d == 0) throw std::invalid_argument("MusicalTime denominator cannot be zero");
    Wide wn = static_cast<Wide>(n);
    Wide wd = static_cast<Wide>(d);
    if (wd < 0) {
        wn = -wn;
        wd = -wd;
    }
    UWide an = wn < 0 ? static_cast<UWide>(-wn) : static_cast<UWide>(wn);
    UWide ad = static_cast<UWide>(wd);
    while (ad != 0) {
        const UWide remainder = an % ad;
        an = ad;
        ad = remainder;
    }
    const UWide divisor = an == 0 ? static_cast<UWide>(wd) : an;
    wn /= static_cast<Wide>(divisor);
    wd /= static_cast<Wide>(divisor);
    numerator = checkedInt64(wn);
    denominator = checkedInt64(wd);
}

double MusicalTime::quarterNotes() const noexcept {
    if (denominator <= 0) return std::numeric_limits<double>::quiet_NaN();
    return static_cast<double>(numerator) / static_cast<double>(denominator);
}

std::string MusicalTime::toString() const {
    return std::to_string(numerator) + "/" + std::to_string(denominator);
}

std::strong_ordering MusicalTime::operator<=>(const MusicalTime& other) const {
    if (denominator <= 0 || other.denominator <= 0) throw std::invalid_argument("cannot compare invalid MusicalTime denominator");
    const Wide lhs = static_cast<Wide>(numerator) * static_cast<Wide>(other.denominator);
    const Wide rhs = static_cast<Wide>(other.numerator) * static_cast<Wide>(denominator);
    if (lhs < rhs) return std::strong_ordering::less;
    if (lhs > rhs) return std::strong_ordering::greater;
    return std::strong_ordering::equal;
}

bool MusicalTime::operator==(const MusicalTime& other) const {
    return (*this <=> other) == std::strong_ordering::equal;
}

MusicalTime MusicalTime::operator+(const MusicalTime& other) const {
    if (denominator <= 0 || other.denominator <= 0) throw std::invalid_argument("cannot add invalid MusicalTime denominator");
    const Wide n = static_cast<Wide>(numerator) * other.denominator +
                   static_cast<Wide>(other.numerator) * denominator;
    const Wide d = static_cast<Wide>(denominator) * other.denominator;
    const auto divisor = gcdWide(static_cast<UWide>(n < 0 ? -n : n), static_cast<UWide>(d));
    return {checkedInt64(n / static_cast<Wide>(divisor)),
            checkedInt64(d / static_cast<Wide>(divisor))};
}

MusicalTime MusicalTime::operator-(const MusicalTime& other) const {
    if (denominator <= 0 || other.denominator <= 0) throw std::invalid_argument("cannot subtract invalid MusicalTime denominator");
    const Wide n = static_cast<Wide>(numerator) * other.denominator -
                   static_cast<Wide>(other.numerator) * denominator;
    const Wide d = static_cast<Wide>(denominator) * other.denominator;
    const auto divisor = gcdWide(static_cast<UWide>(n < 0 ? -n : n), static_cast<UWide>(d));
    return {checkedInt64(n / static_cast<Wide>(divisor)),
            checkedInt64(d / static_cast<Wide>(divisor))};
}

std::uint32_t snapshotSchemaVersion(const Project& project) noexcept {
    const bool hasExternalBinding = std::any_of(project.devices.begin(), project.devices.end(),
        [](const Device& device) { return device.external.has_value(); });
    if (hasExternalBinding) return 3U;
    const bool hasPlaybackMask = std::any_of(project.clips.begin(), project.clips.end(),
        [](const Clip& clip) { return !clip.playbackMask.empty(); });
    const bool hasFreeze = std::any_of(project.tracks.begin(), project.tracks.end(),
        [](const Track& track) { return track.preFaderFreeze.has_value(); });
    return hasPlaybackMask || hasFreeze ? 2U : 1U;
}

void validateClipPlaybackMask(const ClipPlaybackMask& mask) {
    if (mask.schemaVersion != 1) throw std::invalid_argument("unsupported playback-mask schema version");
    if (!validId(mask.takeId) || mask.takeId.size() > 256) {
        throw std::invalid_argument("playback-mask take ID must be nonempty, slash-free, and bounded");
    }
    if (mask.sampleRate == 0 || mask.sampleRate > 768000) {
        throw std::invalid_argument("playback-mask sample rate is outside the supported range");
    }
    if (mask.anchorFrame.has_value() == !mask.anchorSeconds.empty()) {
        throw std::invalid_argument("playback-mask must have exactly one absolute or musical anchor");
    }
    if (!mask.anchorSeconds.empty()) {
        if (mask.anchorSeconds.size() > 128) {
            throw std::invalid_argument("playback-mask musical anchor text exceeds the supported bound");
        }
        const auto seconds = parseCanonicalSeconds(mask.anchorSeconds);
        const auto atProjectRate = TimelineClock::frame_at_seconds(seconds, mask.sampleRate);
        if (!atProjectRate || *atProjectRate > maxPlaybackMaskFrame) {
            throw std::invalid_argument("playback-mask musical anchor exceeds the supported time range");
        }
    }
    if (mask.anchorFrame && *mask.anchorFrame > maxPlaybackMaskFrame) {
        throw std::invalid_argument("playback-mask absolute anchor exceeds the supported time range");
    }
    if (mask.windows.empty() || mask.windows.size() > maxPlaybackMaskWindowsPerClip) {
        throw std::invalid_argument("playback-mask window count is empty or exceeds the limit");
    }
    std::uint64_t previousEnd = 0;
    bool first = true;
    for (const auto& window : mask.windows) {
        if (window.startFrame >= window.endFrame || window.endFrame > maxPlaybackMaskFrame) {
            throw std::invalid_argument("playback-mask window must be nonempty and within the supported time range");
        }
        if (!first && window.startFrame < previousEnd) {
            throw std::invalid_argument("playback-mask windows must be sorted and disjoint");
        }
        first = false;
        previousEnd = window.endFrame;
    }
}

ClipPlaybackMask makeClipPlaybackMask(
    const Project& project, const Clip& oldClip, std::string takeId,
    std::vector<PlaybackWindow> absoluteProjectWindows) {
    if (project.sampleRate == 0 || project.sampleRate > 768000) {
        throw std::invalid_argument("project sample rate is outside the supported mask range");
    }
    if (oldClip.assetId.empty() || !oldClip.patternId.empty()) {
        throw std::invalid_argument("playback masks can only bind to audio clips");
    }
    if (absoluteProjectWindows.empty() ||
        absoluteProjectWindows.size() > maxPlaybackMaskWindowsPerClip) {
        throw std::invalid_argument("playback-mask input window count is empty or exceeds the limit");
    }

    ClipPlaybackMask result;
    result.takeId = std::move(takeId);
    result.sampleRate = project.sampleRate;
    if (oldClip.timebase == ClipTimebase::absolute) {
        result.anchorFrame = oldClip.absoluteFrameAnchor;
    } else if (oldClip.timebase == ClipTimebase::musical) {
        const TimelineClock clock(project, project.sampleRate);
        result.anchorSeconds = canonicalSeconds(clock.seconds_at(oldClip.start));
    } else {
        throw std::invalid_argument("clip has an unsupported timebase");
    }
    result.windows = mergeWindows(std::move(absoluteProjectWindows));
    validateClipPlaybackMask(result);
    return result;
}

std::vector<PlaybackWindow> projectClipPlaybackMask(
    const ClipPlaybackMask& mask, std::uint32_t renderRate) {
    validateClipPlaybackMask(mask);
    if (renderRate == 0 || renderRate > 768000) {
        throw std::invalid_argument("render sample rate is outside the supported mask range");
    }
    std::optional<std::uint64_t> anchor;
    if (mask.anchorFrame) {
        anchor = TimelineClock::scale_frame(*mask.anchorFrame, mask.sampleRate, renderRate);
    } else {
        anchor = TimelineClock::frame_at_seconds(parseCanonicalSeconds(mask.anchorSeconds), renderRate);
    }
    if (!anchor) throw std::overflow_error("playback-mask anchor cannot be represented at render rate");

    std::vector<PlaybackWindow> projected;
    projected.reserve(mask.windows.size());
    for (const auto& window : mask.windows) {
        const auto start = TimelineClock::scale_frame(window.startFrame, mask.sampleRate, renderRate);
        const auto end = TimelineClock::scale_frame(window.endFrame, mask.sampleRate, renderRate);
        if (!start || !end) throw std::overflow_error("playback-mask endpoint cannot be represented at render rate");
        const std::uint64_t localStart = *start > *anchor ? *start - *anchor : 0;
        const std::uint64_t localEnd = *end > *anchor ? *end - *anchor : 0;
        if (localStart < localEnd) projected.push_back({localStart, localEnd});
    }
    return mergeWindows(std::move(projected));
}

std::vector<PlaybackWindow> projectClipPlaybackMasks(
    const Clip& clip, std::uint32_t renderRate) {
    if (clip.playbackMask.size() > maxPlaybackMaskGroupsPerClip) {
        throw std::invalid_argument("clip playback-mask group count exceeds the limit");
    }
    std::size_t sourceWindows = 0;
    std::vector<PlaybackWindow> projected;
    for (const auto& mask : clip.playbackMask) {
        if (mask.windows.size() > maxPlaybackMaskWindowsPerClip - sourceWindows) {
            throw std::invalid_argument("clip playback-mask window count exceeds the limit");
        }
        sourceWindows += mask.windows.size();
        auto group = projectClipPlaybackMask(mask, renderRate);
        projected.insert(projected.end(), group.begin(), group.end());
    }
    return mergeWindows(std::move(projected));
}

ValidationResult validate(const Project& project) {
    ValidationResult result;
    std::unordered_map<std::string, std::string> ids;
    std::unordered_set<std::string> trackIds;
    std::unordered_set<std::string> deviceIds;
    std::unordered_set<std::string> patternIds;
    std::unordered_set<std::string> assetIds;
    std::unordered_set<std::string> outputIds;
    std::unordered_map<std::string, TrackKind> trackKinds;
    std::unordered_map<std::string, std::string> deviceOwners;
    std::size_t masterCount = 0;
    bool hasPlayableTrack = false;
    for (const auto& track : project.tracks) {
        trackIds.insert(track.id);
        trackKinds.emplace(track.id, track.kind);
        if (track.kind == TrackKind::master) ++masterCount;
        if (track.kind != TrackKind::reference) hasPlayableTrack = true;
    }
    for (const auto& device : project.devices) deviceIds.insert(device.id);
    for (const auto& pattern : project.patterns) patternIds.insert(pattern.id);
    for (const auto& asset : project.assets) assetIds.insert(asset.id);

    checkId(result, ids, project.id, "id");
    if (project.schemaVersion != currentSchemaVersion) {
        issue(result, "schemaVersion", "unsupported_schema", "only schema version 1 is supported");
    }
    if (project.sampleRate == 0) issue(result, "sampleRate", "invalid_sample_rate", "sample rate must be positive");
    if (!project.revisionId.empty() && !validId(project.revisionId)) {
        issue(result, "revisionId", "invalid_id", "revision ID must not contain '/'");
    }
    if (!project.parentRevisionId.empty() && !validId(project.parentRevisionId)) {
        issue(result, "parentRevisionId", "invalid_id", "parent revision ID must not contain '/'");
    }

    const auto timingMapIssueCount = result.issues.size();
    if (project.tempoMap.empty()) issue(result, "tempoMap", "empty_tempo_map", "tempo map needs an initial point");
    MusicalTime previousTime{-1, 1};
    for (std::size_t i = 0; i < project.tempoMap.size(); ++i) {
        const auto& point = project.tempoMap[i];
        const std::string path = "tempoMap[" + std::to_string(i) + "]";
        checkTime(result, point.at, path + ".at");
        if (!finite(point.bpm) || point.bpm <= 0.0) issue(result, path + ".bpm", "invalid_tempo", "tempo must be finite and positive");
        if (i && validTime(previousTime) && validTime(point.at) && !(previousTime < point.at)) issue(result, path + ".at", "unsorted_tempo_map", "tempo points must be strictly ordered");
        previousTime = point.at;
        checkExtensions(result, point.extensions, path + ".$extensions", wire::tempoPoint);
    }
    if (!project.tempoMap.empty() && validTime(project.tempoMap.front().at) && !(project.tempoMap.front().at == MusicalTime{0, 1})) {
        issue(result, "tempoMap[0].at", "missing_initial_tempo", "first tempo point must be at quarter-note zero");
    }
    if (project.timeSignatureMap.empty()) issue(result, "timeSignatureMap", "empty_time_signature_map", "time-signature map needs an initial point");
    previousTime = MusicalTime{-1, 1};
    for (std::size_t i = 0; i < project.timeSignatureMap.size(); ++i) {
        const auto& point = project.timeSignatureMap[i];
        const std::string path = "timeSignatureMap[" + std::to_string(i) + "]";
        checkTime(result, point.at, path + ".at");
        if (!point.numerator || !point.denominator) issue(result, path, "invalid_time_signature", "time-signature values must be positive");
        if (i && validTime(previousTime) && validTime(point.at) && !(previousTime < point.at)) issue(result, path + ".at", "unsorted_time_signature_map", "time-signature points must be strictly ordered");
        previousTime = point.at;
        checkExtensions(result, point.extensions, path + ".$extensions", wire::timeSignaturePoint);
    }
    if (!project.timeSignatureMap.empty() && validTime(project.timeSignatureMap.front().at) && !(project.timeSignatureMap.front().at == MusicalTime{0, 1})) {
        issue(result, "timeSignatureMap[0].at", "missing_initial_time_signature", "first time signature must be at quarter-note zero");
    }
    if (project.sampleRate != 0 && result.issues.size() == timingMapIssueCount) {
        try {
            (void)TimelineClock(project);
        } catch (const std::exception& error) {
            issue(result, "tempoMap/timeSignatureMap", "unrepresentable_timeline_boundary",
                  std::string("tempo/meter map cannot be represented at the project sample rate: ") +
                      error.what());
        }
    }

    for (std::size_t i = 0; i < project.outputs.size(); ++i) {
        const auto& output = project.outputs[i];
        const std::string path = "outputs[" + std::to_string(i) + "]";
        checkId(result, ids, output.id, path + ".id");
        outputIds.insert(output.id);
        if (output.channels == 0) issue(result, path + ".channels", "invalid_channel_count", "output must have at least one channel");
        checkExtensions(result, output.extensions, path + ".$extensions", wire::output);
    }

    for (std::size_t i = 0; i < project.tracks.size(); ++i) {
        const auto& track = project.tracks[i];
        const std::string path = "tracks[" + std::to_string(i) + "]";
        checkId(result, ids, track.id, path + ".id");
        trackIds.insert(track.id);
        if (!finite(track.faderDb)) issue(result, path + ".faderDb", "non_finite", "fader value must be finite");
        if (!finite(track.pan)) issue(result, path + ".pan", "non_finite", "pan value must be finite");
        else if (track.pan < -1.0 || track.pan > 1.0) issue(result, path + ".pan", "out_of_range", "pan must be in [-1,1]");
        if (!validTrackKind(track.kind)) issue(result, path + ".kind", "invalid_track_kind", "track kind is not a supported enum value");
        if (track.kind == TrackKind::reference && !track.outputId.empty()) {
            issue(result, path + ".outputId", "reference_routing", "reference tracks are excluded from project routing");
        } else if (track.kind == TrackKind::master) {
            if (!track.outputId.empty() && !outputIds.contains(track.outputId)) issue(result, path + ".outputId", "missing_output", "master output ID must name a declared external output");
            if (track.kind == TrackKind::master && !track.outputId.empty()) {
                const auto output = std::find_if(project.outputs.begin(), project.outputs.end(), [&](const NamedOutput& item) { return item.id == track.outputId; });
                if (output != project.outputs.end() && output->channels != 2) issue(result, path + ".outputId", "non_stereo_master_output", "M1 master output must be stereo");
            }
        } else if (track.kind != TrackKind::reference && !track.outputId.empty()) {
            const auto destination = trackKinds.find(track.outputId);
            if (destination == trackKinds.end() || (destination->second != TrackKind::bus && destination->second != TrackKind::master) || track.outputId == track.id) {
                issue(result, path + ".outputId", "invalid_track_output", "non-master output must name a different bus or master track");
            }
        }
        std::unordered_set<std::string> localDevices;
        for (std::size_t j = 0; j < track.deviceIds.size(); ++j) {
            const auto& id = track.deviceIds[j];
            if (!deviceIds.contains(id)) issue(result, path + ".deviceIds[" + std::to_string(j) + "]", "missing_device", "track references an unknown device");
            if (!localDevices.insert(id).second) issue(result, path + ".deviceIds[" + std::to_string(j) + "]", "duplicate_device_reference", "device appears more than once in track chain");
            const auto [owner, inserted] = deviceOwners.emplace(id, track.id);
            if (!inserted && owner->second != track.id) issue(result, path + ".deviceIds[" + std::to_string(j) + "]", "shared_device", "a device instance can belong to only one track");
        }
        for (std::size_t j = 0; j < track.sends.size(); ++j) {
            const auto& send = track.sends[j];
            const std::string sendPath = path + ".sends[" + std::to_string(j) + "]";
            checkId(result, ids, send.id, sendPath + ".id");
            if (!finite(send.gain) || send.gain < 0.0) issue(result, sendPath + ".gain", "invalid_gain", "send gain must be finite and non-negative");
            checkExtensions(result, send.extensions, sendPath + ".$extensions", wire::send);
        }
        if (track.preFaderFreeze) {
            const auto& freeze = *track.preFaderFreeze;
            const auto freezePath = path + ".preFaderFreeze";
            if (freeze.schemaVersion != legacyTrackFreezeSchemaVersion &&
                freeze.schemaVersion != currentTrackFreezeSchemaVersion) {
                issue(result, freezePath + ".schemaVersion", "unsupported_freeze_schema",
                      "unsupported freeze binding schema version");
            }
            if (freeze.algorithmVersion != 1) {
                issue(result, freezePath + ".algorithmVersion", "unsupported_freeze_algorithm", "only freeze algorithm version 1 is supported");
            }
            if (!validId(freeze.assetId) || freeze.assetId.size() > 256) issue(result, freezePath + ".assetId", "invalid_asset_id", "freeze asset ID must be nonempty, slash-free, and bounded");
            if (!validSha256(freeze.contentHash)) issue(result, freezePath + ".contentHash", "invalid_content_hash", "freeze content hash must be lowercase SHA-256");
            if (!validId(freeze.sourceRevision) || freeze.sourceRevision.size() > 256) issue(result, freezePath + ".sourceRevision", "invalid_revision_id", "freeze source revision must be nonempty, slash-free, and bounded");
            if (!validSha256(freeze.dependencyHash)) issue(result, freezePath + ".dependencyHash", "invalid_dependency_hash", "freeze dependency hash must be lowercase SHA-256");
            if (freeze.sampleRate == 0 || freeze.sampleRate > 768000) {
                issue(result, freezePath + ".sampleRate", "invalid_sample_rate", "freeze sample rate is outside the supported range");
            }
            if (freeze.programEndFrame == 0 ||
                freeze.tailFrames > std::numeric_limits<std::uint64_t>::max() - freeze.programEndFrame ||
                freeze.programEndFrame + freeze.tailFrames > maxTrackFreezeFrames) {
                issue(result, freezePath, "invalid_freeze_frame_range", "freeze frames must be positive, bounded, and non-overflowing");
            }
            if (track.kind != TrackKind::audio && track.kind != TrackKind::instrument) {
                issue(result, freezePath, "invalid_freeze_track", "only audio or instrument tracks can have a PRE-fader freeze");
            }
        }
        checkExtensions(result, track.extensions, path + ".$extensions", wire::track);
    }
    if (masterCount > 1) issue(result, "tracks", "multiple_masters", "a playable project can have at most one master track");
    if (hasPlayableTrack && masterCount != 1) issue(result, "tracks", "missing_master", "playable projects require exactly one master track");

    for (std::size_t i = 0; i < project.devices.size(); ++i) {
        const auto& device = project.devices[i];
        const std::string path = "devices[" + std::to_string(i) + "]";
        checkId(result, ids, device.id, path + ".id");
        deviceIds.insert(device.id);
        const bool hasUppercase = std::any_of(device.kind.begin(), device.kind.end(), [](unsigned char c) { return c >= 'A' && c <= 'Z'; });
        if (device.kind.empty() || device.kind.find('/') != std::string::npos || hasUppercase) issue(result, path + ".kind", "invalid_device_kind", "device kind must be a non-empty lowercase slash-free string");
        if (device.kind == "external" && !device.external) {
            issue(result, path + ".external", "missing_external_binding", "external devices require a typed schema-v3 binding");
        }
        if (!device.algorithmVersion) issue(result, path + ".algorithmVersion", "invalid_algorithm_version", "algorithm version must be positive");
        if (device.external) {
            if (device.kind != "external")
                issue(result, path + ".external", "unexpected_external_binding", "only kind external may contain an external binding");
            if (device.algorithmVersion != 1U)
                issue(result, path + ".algorithmVersion", "unsupported_external_algorithm", "external device algorithm version must be 1");
            try {
                validateExternalBinding(*device.external);
            } catch (const std::exception& error) {
                issue(result, path + ".external", "invalid_external_binding", error.what());
            }
            if (device.parameters.size() > maxExternalParameterDescriptors) {
                issue(result, path + ".parameters", "too_many_external_parameters", "external parameter values exceed the supported bound");
            }
            std::map<std::string, const ExternalParameterDescriptor*, std::less<>> descriptors;
            for (const auto& descriptor : device.external->parameters)
                descriptors.emplace(descriptor.key, &descriptor);
            for (const auto& [key, value] : device.parameters) {
                const auto descriptor = descriptors.find(key);
                if (descriptor == descriptors.end()) {
                    issue(result, path + ".parameters." + key, "unknown_external_parameter", "external parameter values require a stable descriptor");
                } else if (finite(value) &&
                           (value < descriptor->second->minimum || value > descriptor->second->maximum)) {
                    issue(result, path + ".parameters." + key, "external_parameter_out_of_range", "external parameter value is outside its declared range");
                }
            }
        }
        for (const auto& [key, value] : device.parameters) {
            if (key.empty() || key.find('/') != std::string::npos) issue(result, path + ".parameters." + key, "invalid_parameter_key", "parameter key must be non-empty and slash-free");
            if (!finite(value)) issue(result, path + ".parameters." + key, "non_finite", "parameter value must be finite");
        }
        if (!deviceAssetIdsNormalized(device)) issue(result, path + ".assetIds", "device_asset_ids_not_normalized", "device asset IDs must be unique and include every pad asset");
        std::unordered_set<std::string> seenAssets;
        for (std::size_t j = 0; j < device.assetIds.size(); ++j) {
            const auto& assetId = device.assetIds[j];
            if (!validId(assetId)) issue(result, path + ".assetIds[" + std::to_string(j) + "]", "invalid_asset_id", "asset ID must be non-empty and slash-free");
            if (!seenAssets.insert(assetId).second) issue(result, path + ".assetIds[" + std::to_string(j) + "]", "duplicate_asset_reference", "device asset references must be deduplicated");
            if (!assetIds.contains(assetId)) issue(result, path + ".assetIds[" + std::to_string(j) + "]", "missing_asset", "device references an unknown asset: " + assetId);
        }
        std::unordered_set<std::uint8_t> padKeys;
        if (!device.pads.empty() && device.kind != "sampler" && device.kind != "drums") {
            issue(result, path + ".pads", "invalid_device_kind", "sample pads require a sampler or drums device");
        }
        for (std::size_t j = 0; j < device.pads.size(); ++j) {
            const auto& pad = device.pads[j];
            const std::string padPath = path + ".pads[" + std::to_string(j) + "]";
            checkId(result, ids, pad.id, padPath + ".id");
            if (pad.key > 127) issue(result, padPath + ".key", "invalid_midi_key", "pad key must be in [0,127]");
            if (!padKeys.insert(pad.key).second) issue(result, padPath + ".key", "duplicate_pad_key", "MIDI keys must be unique within a device");
            if (pad.rootKey > 127) issue(result, padPath + ".rootKey", "invalid_root_key", "root key must be in [0,127]");
            if (!validId(pad.assetId)) issue(result, padPath + ".assetId", "invalid_asset_id", "pad asset ID must be non-empty and slash-free");
            if (!assetIds.contains(pad.assetId)) issue(result, padPath + ".assetId", "missing_asset", "pad references an unknown asset");
            const auto asset = std::find_if(project.assets.begin(), project.assets.end(), [&](const Asset& item) { return item.id == pad.assetId; });
            if (asset != project.assets.end()) {
                if (!asset->frames) issue(result, padPath + ".assetId", "missing_asset_frames", "sample pad asset must declare its original frame count");
                if (pad.endFrame > asset->frames) issue(result, padPath + ".endFrame", "sample_frame_out_of_asset", "pad end frame exceeds asset frames");
            }
            if (pad.endFrame <= pad.startFrame) issue(result, padPath + ".endFrame", "invalid_sample_range", "pad sample range must be non-empty [startFrame,endFrame)");
            const std::uint64_t sliceFrames = pad.endFrame > pad.startFrame ? pad.endFrame - pad.startFrame : 0;
            if (pad.loop && (pad.loopStartFrame < pad.startFrame || pad.loopEndFrame > pad.endFrame || pad.loopStartFrame >= pad.loopEndFrame)) {
                issue(result, padPath + ".loopStartFrame", "invalid_loop_range", "loop range must be a non-empty subrange of the sample slice");
            }
            if (pad.fadeInFrames > sliceFrames || pad.fadeOutFrames > sliceFrames) issue(result, padPath, "invalid_fade_range", "pad fades cannot exceed the sample slice");
            if (!finite(pad.tuningCents)) issue(result, padPath + ".tuningCents", "non_finite", "pad tuning must be finite");
            if (!finite(pad.gain) || pad.gain < 0.0) issue(result, padPath + ".gain", "invalid_gain", "pad gain must be finite and non-negative");
            if (!finite(pad.attackMs) || pad.attackMs < 0.0 || !finite(pad.decayMs) || pad.decayMs < 0.0 ||
                !finite(pad.releaseMs) || pad.releaseMs < 0.0 || !finite(pad.pitchEnvDecayMs) || pad.pitchEnvDecayMs < 0.0) {
                issue(result, padPath, "invalid_envelope", "pad envelope times must be finite and non-negative");
            }
            if (!finite(pad.sustain) || pad.sustain < 0.0 || pad.sustain > 1.0) issue(result, padPath + ".sustain", "invalid_envelope", "pad sustain must be finite and in [0,1]");
            if (!finite(pad.pitchEnvSemitones)) issue(result, padPath + ".pitchEnvSemitones", "non_finite", "pitch envelope amount must be finite");
            if (!pad.outputTrackId.empty()) {
                const auto output = trackKinds.find(pad.outputTrackId);
                if (output == trackKinds.end()) issue(result, padPath + ".outputTrackId", "missing_output_track", "pad output track does not exist");
                else if (output->second != TrackKind::bus) issue(result, padPath + ".outputTrackId", "invalid_pad_output", "pad output must name a bus track");
                const auto owner = deviceOwners.find(device.id);
                if (owner != deviceOwners.end() && owner->second == pad.outputTrackId) issue(result, padPath + ".outputTrackId", "pad_output_cycle", "pad cannot output to its owning track");
            }
            checkExtensions(result, pad.extensions, padPath + ".$extensions", wire::samplePad);
        }
        if (!device.sidechainTrackId.empty() && !trackIds.contains(device.sidechainTrackId)) {
            issue(result, path + ".sidechainTrackId", "missing_track", "sidechain source track does not exist");
        }
        if (!device.sidechainTrackId.empty()) {
            const auto owner = deviceOwners.find(device.id);
            if (owner != deviceOwners.end() && owner->second == device.sidechainTrackId) {
                issue(result, path + ".sidechainTrackId", "self_sidechain", "device cannot use its own track as external sidechain source");
            }
            if (!detail::supports_direct_device_sidechain(device.kind)) {
                const std::string message = device.kind == "mastering"
                    ? "mastering device " + device.id +
                          " does not support sidechain input; route its detector to a supported dynamics effect"
                    : "modular instrument " + device.id + " does not accept sidechain input";
                issue(result, path + ".sidechainTrackId", "unsupported_sidechain_kind",
                      message);
            }
        }
        checkExtensions(result, device.extensions, path + ".$extensions", wire::device,
                        device.external || device.kind == "external"
                            ? std::span<const std::string_view>(kExternalDeviceField)
                            : std::span<const std::string_view>{});
    }

    for (std::size_t i = 0; i < project.patterns.size(); ++i) {
        const auto& pattern = project.patterns[i];
        const std::string path = "patterns[" + std::to_string(i) + "]";
        checkId(result, ids, pattern.id, path + ".id");
        patternIds.insert(pattern.id);
        checkTime(result, pattern.loopDuration, path + ".loopDuration");
        for (std::size_t j = 0; j < pattern.notes.size(); ++j) {
            const auto& note = pattern.notes[j];
            const std::string notePath = path + ".notes[" + std::to_string(j) + "]";
            checkId(result, ids, note.id, notePath + ".id");
            checkTime(result, note.start, notePath + ".start");
            checkTime(result, note.length, notePath + ".length");
            if (validTime(note.length) && note.length.numerator <= 0) issue(result, notePath + ".length", "invalid_duration", "note duration must be positive");
            if (!finite(note.cents)) issue(result, notePath + ".cents", "non_finite", "note cents must be finite");
            if (!finite(note.velocity) || note.velocity < 0.0 || note.velocity > 1.0) issue(result, notePath + ".velocity", "invalid_velocity", "velocity must be finite and in [0,1]");
            if (note.pitch > 127) issue(result, notePath + ".pitch", "invalid_pitch", "MIDI pitch must be in [0,127]");
            if (note.channel > 15) issue(result, notePath + ".channel", "invalid_midi_channel", "MIDI channel must be in [0,15]");
            const auto checkExpression = [&](const std::vector<ExpressionPoint>& points, std::string_view key) {
                MusicalTime prev{-1, 1};
                for (std::size_t k = 0; k < points.size(); ++k) {
                    const auto& point = points[k];
                    const std::string exprPath = notePath + "." + std::string(key) + "[" + std::to_string(k) + "]";
                    checkTime(result, point.offset, exprPath + ".offset");
                    if (k && validTime(prev) && validTime(point.offset) && !(prev < point.offset)) issue(result, exprPath + ".offset", "unsorted_expression", "expression points must be strictly ordered");
                    prev = point.offset;
                    if (!finite(point.value)) issue(result, exprPath + ".value", "non_finite", "expression value must be finite");
                    checkExtensions(result, point.extensions, exprPath + ".$extensions",
                                    wire::expressionPoint);
                }
            };
            checkExpression(note.pitchExpression, "pitchExpression");
            checkExpression(note.pressureExpression, "pressureExpression");
            checkExpression(note.timbreExpression, "timbreExpression");
            checkExtensions(result, note.extensions, notePath + ".$extensions", wire::note);
        }
        std::optional<MusicalTime> previousControlTime;
        for (std::size_t j = 0; j < pattern.midiControls.size(); ++j) {
            const auto& control = pattern.midiControls[j];
            const std::string controlPath = path + ".midiControls[" + std::to_string(j) + "]";
            checkId(result, ids, control.id, controlPath + ".id");
            checkTime(result, control.at, controlPath + ".at");
            if (previousControlTime && validTime(*previousControlTime) && validTime(control.at) &&
                control.at < *previousControlTime) {
                issue(result, controlPath + ".at", "unsorted_midi_controls", "MIDI controls must be ordered by time; equal-time order is preserved");
            }
            previousControlTime = control.at;
            if (control.channel > 15) issue(result, controlPath + ".channel", "invalid_midi_channel", "MIDI channel must be in [0,15]");
            if (!validMidiControlKind(control.kind)) {
                issue(result, controlPath + ".kind", "invalid_midi_control_kind", "MIDI control kind must be controlChange or pitchBend");
            } else if (control.kind == MidiControlKind::controlChange) {
                if (control.controller > 127) issue(result, controlPath + ".controller", "invalid_midi_controller", "MIDI controller must be in [0,127]");
                if (control.value > 127) issue(result, controlPath + ".value", "invalid_midi_control_value", "control-change value must be in [0,127]");
            } else {
                if (control.controller != 0) issue(result, controlPath + ".controller", "invalid_midi_controller", "pitch-bend controller must be zero");
                if (control.value > 16383) issue(result, controlPath + ".value", "invalid_midi_control_value", "pitch-bend value must be in [0,16383]");
            }
            checkExtensions(result, control.extensions, controlPath + ".$extensions",
                            wire::midiControlPoint);
        }
        checkExtensions(result, pattern.extensions, path + ".$extensions", wire::pattern);
    }

    for (std::size_t i = 0; i < project.assets.size(); ++i) {
        const auto& asset = project.assets[i];
        const std::string path = "assets[" + std::to_string(i) + "]";
        checkId(result, ids, asset.id, path + ".id");
        assetIds.insert(asset.id);
        if (asset.channels && !asset.sampleRate) issue(result, path + ".sampleRate", "invalid_asset_metadata", "assets with channels must specify a sample rate");
        checkExtensions(result, asset.extensions, path + ".$extensions", wire::asset);
    }
    for (std::size_t i = 0; i < project.tracks.size(); ++i) {
        const auto& track = project.tracks[i];
        if (!track.preFaderFreeze) continue;
        const auto& freeze = *track.preFaderFreeze;
        const std::string freezePath = "tracks[" + std::to_string(i) + "].preFaderFreeze";
        const auto asset = std::find_if(project.assets.begin(), project.assets.end(),
            [&](const Asset& value) { return value.id == freeze.assetId; });
        if (asset == project.assets.end()) {
            issue(result, freezePath + ".assetId", "missing_freeze_asset", "freeze binding references a missing managed asset");
        } else if (freeze.tailFrames <= std::numeric_limits<std::uint64_t>::max() - freeze.programEndFrame) {
            const auto frames = freeze.programEndFrame + freeze.tailFrames;
            if (asset->contentHash != freeze.contentHash || asset->sampleRate != freeze.sampleRate ||
                asset->channels != 2 || asset->frames != frames) {
                issue(result, freezePath, "freeze_asset_mismatch", "freeze asset hash, rate, stereo layout, or frame count does not match its binding");
            }
        }
    }

    // References can be validated after all declarations have been collected.
    for (std::size_t i = 0; i < project.tracks.size(); ++i) {
        const auto& track = project.tracks[i];
        const std::string path = "tracks[" + std::to_string(i) + "]";
        for (std::size_t j = 0; j < track.sends.size(); ++j) {
            const auto& send = track.sends[j];
            const auto destination = trackKinds.find(send.targetTrackId);
            if (destination != trackKinds.end() && destination->second == TrackKind::reference) issue(result, path + ".sends[" + std::to_string(j) + "].targetTrackId", "reference_routing", "reference tracks are excluded from project routing");
            if (!trackIds.contains(send.targetTrackId)) issue(result, path + ".sends[" + std::to_string(j) + "].targetTrackId", "missing_track", "send target track does not exist");
        }
    }
    std::size_t totalMaskGroups = 0;
    std::size_t totalMaskWindows = 0;
    for (std::size_t i = 0; i < project.clips.size(); ++i) {
        const auto& clip = project.clips[i];
        const std::string path = "clips[" + std::to_string(i) + "]";
        checkId(result, ids, clip.id, path + ".id");
        if (!trackIds.contains(clip.trackId)) issue(result, path + ".trackId", "missing_track", "clip track does not exist");
        checkTime(result, clip.start, path + ".start");
        checkTime(result, clip.length, path + ".length");
        checkTime(result, clip.sourceOffset, path + ".sourceOffset");
        if (validTime(clip.length) && clip.length.numerator <= 0) issue(result, path + ".length", "invalid_duration", "clip duration must be positive");
        const bool hasPattern = !clip.patternId.empty();
        const bool hasAsset = !clip.assetId.empty();
        if (hasPattern == hasAsset) issue(result, path, "invalid_clip_source", "clip must reference exactly one pattern or asset");
        if (hasPattern && !patternIds.contains(clip.patternId)) issue(result, path + ".patternId", "missing_pattern", "clip references an unknown pattern");
        if (hasAsset && !assetIds.contains(clip.assetId)) issue(result, path + ".assetId", "missing_asset", "clip references an unknown asset");
        if (hasAsset && assetIds.contains(clip.assetId)) {
            const auto asset = std::find_if(project.assets.begin(), project.assets.end(), [&](const Asset& item) { return item.id == clip.assetId; });
            if (asset != project.assets.end() && asset->frames > 0 &&
                (clip.sourceStartFrame > asset->frames || clip.sourceEndFrame > asset->frames)) {
                issue(result, path + ".sourceStartFrame", "source_range_out_of_asset", "clip source frame range exceeds its asset");
            }
        }
        if (!clip.playbackMask.empty()) {
            if (hasPattern || !hasAsset) {
                issue(result, path + ".playbackMask", "invalid_masked_clip_source", "playback masks require an audio asset clip");
            }
            if (clip.playbackMask.size() > maxPlaybackMaskGroupsPerClip ||
                clip.playbackMask.size() > maxPlaybackMaskGroupsPerProject - totalMaskGroups) {
                issue(result, path + ".playbackMask", "too_many_mask_groups", "playback-mask group count exceeds the supported limit");
            } else {
                totalMaskGroups += clip.playbackMask.size();
            }
            std::size_t clipMaskWindows = 0;
            for (std::size_t j = 0; j < clip.playbackMask.size(); ++j) {
                const auto& mask = clip.playbackMask[j];
                const std::string maskPath = path + ".playbackMask[" + std::to_string(j) + "]";
                if (mask.windows.size() > maxPlaybackMaskWindowsPerClip - clipMaskWindows ||
                    mask.windows.size() > maxPlaybackMaskWindowsPerProject - totalMaskWindows) {
                    issue(result, maskPath + ".windows", "too_many_mask_windows", "playback-mask window count exceeds the supported limit");
                } else {
                    clipMaskWindows += mask.windows.size();
                    totalMaskWindows += mask.windows.size();
                }
                try {
                    validateClipPlaybackMask(mask);
                } catch (const std::exception& error) {
                    issue(result, maskPath, "invalid_playback_mask", error.what());
                }
            }
        }
        if (!validClipTimebase(clip.timebase)) issue(result, path + ".timebase", "invalid_timebase", "clip timebase is not a supported enum value");
        if (clip.sourceEndFrame && clip.sourceEndFrame <= clip.sourceStartFrame) issue(result, path + ".sourceEndFrame", "invalid_source_range", "source end frame must follow source start frame");
        if (clip.timebase == ClipTimebase::absolute && !clip.absoluteDurationFrames) issue(result, path + ".absoluteDurationFrames", "invalid_absolute_duration", "absolute-time clips require a positive frame duration");
        if (clip.timebase == ClipTimebase::absolute &&
            clip.absoluteDurationFrames > std::numeric_limits<std::uint64_t>::max() - clip.absoluteFrameAnchor) {
            issue(result, path + ".absoluteDurationFrames", "absolute_frame_overflow", "absolute clip frame interval overflows uint64");
        }
        if (!finite(clip.gain) || clip.gain < 0.0) issue(result, path + ".gain", "invalid_gain", "clip gain must be finite and non-negative");
        checkExtensions(result, clip.extensions, path + ".$extensions", wire::clip);
    }

    std::set<ParameterAddress> automationTargets;
    for (std::size_t i = 0; i < project.automation.size(); ++i) {
        const auto& lane = project.automation[i];
        const std::string path = "automation[" + std::to_string(i) + "]";
        checkId(result, ids, lane.id, path + ".id");
        checkAddress(result, lane.target, path + ".target");
        if (!lane.points.empty() && !automationTargets.insert(lane.target).second) {
            issue(result, path + ".target", "duplicate_automation_target",
                  "multiple automation lanes target one parameter; merge them before compile");
        }
        if (!deviceIds.contains(lane.target.deviceId)) issue(result, path + ".target.deviceId", "missing_device", "automation target device does not exist");
        if (lane.interpolation != "step" && lane.interpolation != "linear" && lane.interpolation != "cubic") issue(result, path + ".interpolation", "invalid_interpolation", "interpolation must be step, linear, or cubic");
        MusicalTime prev{-1, 1};
        for (std::size_t j = 0; j < lane.points.size(); ++j) {
            const auto& point = lane.points[j];
            const std::string pointPath = path + ".points[" + std::to_string(j) + "]";
            checkTime(result, point.at, pointPath + ".at");
            if (j && validTime(prev) && validTime(point.at) && !(prev < point.at)) issue(result, pointPath + ".at", "unsorted_automation", "automation points must be strictly ordered");
            prev = point.at;
            if (!finite(point.value)) issue(result, pointPath + ".value", "non_finite", "automation values must be finite");
            checkExtensions(result, point.extensions, pointPath + ".$extensions",
                            wire::automationPoint);
        }
        checkExtensions(result, lane.extensions, path + ".$extensions", wire::automation);
    }
    for (std::size_t i = 0; i < project.modulations.size(); ++i) {
        const auto& modulation = project.modulations[i];
        const std::string path = "modulations[" + std::to_string(i) + "]";
        checkId(result, ids, modulation.id, path + ".id");
        if (!deviceIds.contains(modulation.sourceDeviceId)) issue(result, path + ".sourceDeviceId", "missing_device", "modulation source device does not exist");
        if (modulation.sourcePort.empty() || modulation.sourcePort.find('/') != std::string::npos) {
            issue(result, path + ".sourcePort", "invalid_source_port", "source port must be non-empty and slash-free");
        }
        checkAddress(result, modulation.target, path + ".target");
        if (!deviceIds.contains(modulation.target.deviceId)) issue(result, path + ".target.deviceId", "missing_device", "modulation target device does not exist");
        if (!finite(modulation.amount)) issue(result, path + ".amount", "non_finite", "modulation amount must be finite");
        if (modulation.mapping != "linear" && modulation.mapping != "unipolar" && modulation.mapping != "exponential" && modulation.mapping != "octave" && modulation.mapping != "octaves") issue(result, path + ".mapping", "invalid_mapping", "unsupported modulation mapping");
        checkExtensions(result, modulation.extensions, path + ".$extensions", wire::modulation);
    }

    checkExtensions(result, project.extensions, "$extensions", wire::project);
    for (auto& catalogIssue : validate_catalog_automation(project)) {
        issue(result, std::move(catalogIssue.path), std::move(catalogIssue.code),
              std::move(catalogIssue.message));
    }
    return result;
}

Track* findTrack(Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.tracks.begin(), project.tracks.end(), [id](const Track& item) { return item.id == id; });
    return it == project.tracks.end() ? nullptr : &*it;
}
const Track* findTrack(const Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.tracks.begin(), project.tracks.end(), [id](const Track& item) { return item.id == id; });
    return it == project.tracks.end() ? nullptr : &*it;
}
Device* findDevice(Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.devices.begin(), project.devices.end(), [id](const Device& item) { return item.id == id; });
    return it == project.devices.end() ? nullptr : &*it;
}
const Device* findDevice(const Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.devices.begin(), project.devices.end(), [id](const Device& item) { return item.id == id; });
    return it == project.devices.end() ? nullptr : &*it;
}
std::string formatParameterAddress(const ParameterAddress& address) {
    if (!validId(address.deviceId) || address.key.empty() || address.key.find('/') != std::string::npos) {
        throw std::invalid_argument("parameter address components must be non-empty and slash-free");
    }
    return address.deviceId + "/" + address.key;
}

ParameterAddress parseParameterAddress(std::string_view address) {
    const auto separator = address.find('/');
    if (separator == std::string_view::npos || separator == 0 || separator + 1 == address.size() ||
        address.find('/', separator + 1) != std::string_view::npos) {
        throw std::invalid_argument("parameter address must be exactly deviceId/key");
    }
    ParameterAddress result{std::string(address.substr(0, separator)), std::string(address.substr(separator + 1))};
    if (!validId(result.deviceId) || !validId(result.key)) {
        throw std::invalid_argument("parameter address components must be slash-free");
    }
    return result;
}

double* findParameter(Project& project, const ParameterAddress& address) noexcept {
    auto* device = findDevice(project, address.deviceId);
    if (!device) return nullptr;
    const auto it = device->parameters.find(address.key);
    return it == device->parameters.end() ? nullptr : &it->second;
}

const double* findParameter(const Project& project, const ParameterAddress& address) noexcept {
    const auto* device = findDevice(project, address.deviceId);
    if (!device) return nullptr;
    const auto it = device->parameters.find(address.key);
    return it == device->parameters.end() ? nullptr : &it->second;
}

Pattern* findPattern(Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.patterns.begin(), project.patterns.end(), [id](const Pattern& item) { return item.id == id; });
    return it == project.patterns.end() ? nullptr : &*it;
}
const Pattern* findPattern(const Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.patterns.begin(), project.patterns.end(), [id](const Pattern& item) { return item.id == id; });
    return it == project.patterns.end() ? nullptr : &*it;
}
Clip* findClip(Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.clips.begin(), project.clips.end(), [id](const Clip& item) { return item.id == id; });
    return it == project.clips.end() ? nullptr : &*it;
}
const Clip* findClip(const Project& project, std::string_view id) noexcept {
    const auto it = std::find_if(project.clips.begin(), project.clips.end(), [id](const Clip& item) { return item.id == id; });
    return it == project.clips.end() ? nullptr : &*it;
}
void normalizeDeviceAssetIds(Device& device) {
    std::vector<Id> normalized;
    normalized.reserve(device.assetIds.size() + device.pads.size());
    std::unordered_set<Id> seen;
    seen.reserve(device.assetIds.size() + device.pads.size());
    for (const auto& id : device.assetIds) {
        if (seen.insert(id).second) normalized.push_back(id);
    }
    std::set<Id> padAssetIds;
    for (const auto& pad : device.pads) {
        if (!pad.assetId.empty()) padAssetIds.insert(pad.assetId);
    }
    for (const auto& id : padAssetIds) {
        if (seen.insert(id).second) normalized.push_back(id);
    }
    device.assetIds = std::move(normalized);
}

bool deviceAssetIdsNormalized(const Device& device) noexcept {
    for (std::size_t i = 0; i < device.assetIds.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (device.assetIds[i] == device.assetIds[j]) return false;
        }
    }
    for (const auto& pad : device.pads) {
        if (pad.assetId.empty() ||
            std::find(device.assetIds.begin(), device.assetIds.end(), pad.assetId) == device.assetIds.end()) {
            return false;
        }
    }
    return true;
}

} // namespace divisi
