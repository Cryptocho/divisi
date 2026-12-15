#include <divisi/freeze.hpp>

#include <divisi/catalog.hpp>
#include <divisi/modular.hpp>
#include <divisi/modular_codec.hpp>

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>


namespace divisi {
namespace {

bool consumesSidechain(const Device& device) noexcept {
    // Instruments and sampler voices are rendered as sources; the Engine only
    // asks for detector input while processing an effect device.
    return device.kind != "synth" && device.kind != "modular" &&
           device.kind != "sampler" && device.kind != "drums";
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

bool validStableReference(std::string_view id) noexcept {
    return !id.empty() && id.find('/') == std::string_view::npos;
}

using Json = nlohmann::json;
using Wide = __int128_t;
using UWide = __uint128_t;

bool validFreezeDeviceKind(std::string_view kind) noexcept {
    if (kind == "synth" || kind == "modular" ||
        kind == "sampler" || kind == "drums") return true;
    return kind == "external" || kind == "envelope" || kind == "filter" || kind == "gain" ||
           kind == "saturation" || kind == "reverb" || kind == "equalizer" ||
           kind == "compressor" || kind == "delay" || kind == "limiter" ||
           kind == "stereo_width" || kind == "lfo" || kind == "macro" ||
           kind == "mastering";
}

bool validFreezeDeviceVersion(const Device& device) noexcept {
    if (device.kind == "external")
        return device.algorithmVersion == 1U && device.external.has_value();
    if (device.kind == "synth")
        return device.algorithmVersion == 1U || device.algorithmVersion == 2U;
    return device.algorithmVersion == 1U;
}

Json modularPatchValue(const Device& device) {
    const auto found = device.extensions.rawValues.find("modular_patch");
    if (found == device.extensions.rawValues.end())
        return modularPatchToJson(modular::PatchGraph::default_patch());
    const Json patch = Json::parse(found->second);
    const ModularPatchDecodeResult decoded = parseModularPatch(patch);
    if (!decoded) throw std::invalid_argument("invalid modular_patch extension");
    return modularPatchToJson(*decoded.graph);
}

UWide magnitude(std::int64_t value) noexcept {
    if (value >= 0) return static_cast<UWide>(value);
    return static_cast<UWide>(-(static_cast<Wide>(value)));
}

UWide gcd(UWide lhs, UWide rhs) noexcept {
    while (rhs != 0) {
        const UWide remainder = lhs % rhs;
        lhs = rhs;
        rhs = remainder;
    }
    return lhs;
}

Json timeValue(const MusicalTime& time) {
    if (time.denominator <= 0) throw std::invalid_argument("invalid rational time");
    const UWide divisor = gcd(magnitude(time.numerator), static_cast<UWide>(time.denominator));
    if (divisor == 0 || divisor > static_cast<UWide>(std::numeric_limits<std::int64_t>::max()))
        throw std::invalid_argument("invalid rational time");
    const auto divisor64 = static_cast<std::int64_t>(divisor);
    return Json{{"n", time.numerator / divisor64}, {"d", time.denominator / divisor64}};
}

Json finiteNumber(double value) {
    if (!std::isfinite(value)) throw std::invalid_argument("non-finite signal value");
    // JSON's numeric model distinguishes -0.0 textually although it has the
    // same DSP meaning. Canonicalize both signed zeroes.
    return value == 0.0 ? Json(0.0) : Json(value);
}

std::string normalizedHash(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch);
    });
    return value;
}

std::string sha256(std::string_view bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &size, EVP_sha256(), nullptr) != 1 ||
        size != 32U) {
        throw std::runtime_error("SHA-256 computation failed");
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.resize(64);
    for (std::size_t index = 0; index < 32; ++index) {
        result[index * 2] = hex[digest[index] >> 4U];
        result[index * 2 + 1] = hex[digest[index] & 0x0fU];
    }
    return result;
}

Json expressionValue(const std::vector<ExpressionPoint>& points) {
    Json result = Json::array();
    for (const ExpressionPoint& point : points) {
        result.push_back(Json{{"offset", timeValue(point.offset)}, {"value", finiteNumber(point.value)}});
    }
    return result;
}

Json noteValue(const Note& note) {
    return Json{
        {"id", note.id}, {"start", timeValue(note.start)}, {"length", timeValue(note.length)},
        {"pitch", note.pitch}, {"cents", finiteNumber(note.cents)},
        {"velocity", finiteNumber(note.velocity)}, {"channel", note.channel},
        {"pitch_expression", expressionValue(note.pitchExpression)},
        {"pressure_expression", expressionValue(note.pressureExpression)},
        {"timbre_expression", expressionValue(note.timbreExpression)}};
}

Json midiControlValue(const MidiControlPoint& point) {
    if (point.kind != MidiControlKind::controlChange &&
        point.kind != MidiControlKind::pitchBend)
        throw std::invalid_argument("invalid MIDI control kind");
    return Json{{"id", point.id}, {"at", timeValue(point.at)},
                {"kind", point.kind == MidiControlKind::controlChange ? "cc" : "pitch_bend"},
                {"channel", point.channel}, {"controller", point.controller}, {"value", point.value}};
}

Json maskValue(const ClipPlaybackMask& group) {
    if (group.schemaVersion != 1U || !validStableReference(group.takeId) ||
        group.sampleRate == 0U)
        throw std::invalid_argument("invalid playback mask binding");
    Json windows = Json::array();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> normalizedWindows;
    normalizedWindows.reserve(group.windows.size());
    for (const PlaybackWindow& window : group.windows) {
        if (window.endFrame <= window.startFrame)
            throw std::invalid_argument("invalid playback mask window");
        normalizedWindows.emplace_back(window.startFrame, window.endFrame);
    }
    std::sort(normalizedWindows.begin(), normalizedWindows.end());
    std::vector<std::pair<std::uint64_t, std::uint64_t>> mergedWindows;
    for (const auto& window : normalizedWindows) {
        if (mergedWindows.empty() || window.first > mergedWindows.back().second) {
            mergedWindows.push_back(window);
        } else if (window.second > mergedWindows.back().second) {
            mergedWindows.back().second = window.second;
        }
    }
    for (const auto& [start, end] : mergedWindows)
        windows.push_back(Json{{"start_frame", start}, {"end_frame", end}});

    Json anchor = nullptr;
    if (group.anchorFrame) anchor = *group.anchorFrame;
    return Json{{"schema_version", group.schemaVersion}, {"take_id", group.takeId},
                {"sample_rate", group.sampleRate}, {"anchor_frame", std::move(anchor)},
                {"anchor_seconds", group.anchorSeconds}, {"windows", std::move(windows)}};
}

Json clipValue(const Clip& clip) {
    std::vector<Json> masks;
    masks.reserve(clip.playbackMask.size());
    for (const ClipPlaybackMask& group : clip.playbackMask) {
        if (group.schemaVersion != 1U) throw std::invalid_argument("unknown playback mask schema");
        masks.push_back(maskValue(group));
    }
    if (clip.timebase != ClipTimebase::musical && clip.timebase != ClipTimebase::absolute)
        throw std::invalid_argument("invalid clip timebase");
    std::sort(masks.begin(), masks.end(), [](const Json& lhs, const Json& rhs) {
        return lhs.dump() < rhs.dump();
    });
    masks.erase(std::unique(masks.begin(), masks.end()), masks.end());
    return Json{
        {"id", clip.id}, {"track_id", clip.trackId}, {"start", timeValue(clip.start)},
        {"length", timeValue(clip.length)},
        {"timebase", clip.timebase == ClipTimebase::musical ? "musical" : "absolute"},
        {"pattern_id", clip.patternId}, {"asset_id", clip.assetId},
        {"source_start_frame", clip.sourceStartFrame}, {"source_end_frame", clip.sourceEndFrame},
        {"loop", clip.loop}, {"transpose", clip.transpose}, {"gain", finiteNumber(clip.gain)},
        {"source_offset", timeValue(clip.sourceOffset)},
        {"absolute_frame_anchor", clip.absoluteFrameAnchor},
        {"absolute_duration_frames", clip.absoluteDurationFrames},
        {"playback_mask", std::move(masks)}};
}

Json padValue(const SamplePad& pad, bool includeRoute) {
    return Json{
        {"id", pad.id}, {"key", pad.key}, {"asset_id", pad.assetId},
        {"start_frame", pad.startFrame}, {"end_frame", pad.endFrame},
        {"root_key", pad.rootKey}, {"tuning_cents", finiteNumber(pad.tuningCents)},
        {"gain", finiteNumber(pad.gain)}, {"loop_start_frame", pad.loopStartFrame},
        {"loop_end_frame", pad.loopEndFrame}, {"loop", pad.loop},
        {"fade_in_frames", pad.fadeInFrames}, {"fade_out_frames", pad.fadeOutFrames},
        {"attack_ms", finiteNumber(pad.attackMs)}, {"decay_ms", finiteNumber(pad.decayMs)},
        {"sustain", finiteNumber(pad.sustain)}, {"release_ms", finiteNumber(pad.releaseMs)},
        {"pitch_env_semitones", finiteNumber(pad.pitchEnvSemitones)},
        {"pitch_env_decay_ms", finiteNumber(pad.pitchEnvDecayMs)},
        {"choke_group", pad.chokeGroup},
        {"output_track_id", includeRoute ? Json(pad.outputTrackId) : Json("")}};
}

Json assetValue(const Asset& asset) {
    if (asset.contentHash.empty()) throw std::invalid_argument("asset has no stable content hash");
    return Json{{"id", asset.id}, {"content_hash", normalizedHash(asset.contentHash)},
                {"media_type", asset.mediaType}, {"sample_rate", asset.sampleRate},
                {"channels", asset.channels}, {"frames", asset.frames}};
}

Json tempoValue(const TempoPoint& point) {
    if (!std::isfinite(point.bpm) || point.bpm <= 0.0)
        throw std::invalid_argument("invalid tempo value");
    return Json{{"at", timeValue(point.at)}, {"bpm", finiteNumber(point.bpm)}};
}

Json meterValue(const TimeSignaturePoint& point) {
    return Json{{"at", timeValue(point.at)}, {"numerator", point.numerator},
                {"denominator", point.denominator}};
}

template <typename T>
std::map<Id, std::vector<const T*>, std::less<>> indexById(const std::vector<T>& values) {
    std::map<Id, std::vector<const T*>, std::less<>> result;
    for (const T& value : values) result[value.id].push_back(&value);
    return result;
}

struct RouteDependency {
    Id source;
    Id target;
    Id routeId;
    std::string kind;
    double gain{1.0};
    bool preFader{false};
    bool postSignal{false};
};

class DependencyAnalyzer final {
public:
    DependencyAnalyzer(const Project& project, std::string_view targetTrackId,
                       bool legacyPadScope = false)
        : project_(project), targetId_(targetTrackId), legacyPadScope_(legacyPadScope),
          tracks_(indexById(project.tracks)),
          devices_(indexById(project.devices)), patterns_(indexById(project.patterns)),
          assets_(indexById(project.assets)) {
        for (const Track& track : project_.tracks) {
            for (const Id& deviceId : track.deviceIds) deviceOwners_[deviceId].push_back(track.id);
        }
    }

    FreezeDependencyClosure analyze() {
        const Track* target = findTrack(targetId_);
        if (target == nullptr) return finish();
        if (!validTrackKind(target->kind) ||
            (target->kind != TrackKind::audio && target->kind != TrackKind::instrument)) {
            fail("freeze supports audio or instrument tracks only", {target->id});
            return finish();
        }
        if (project_.sampleRate == 0U || project_.tempoMap.empty() || project_.timeSignatureMap.empty()) {
            fail("project timing inputs are incomplete", {target->id});
            return finish();
        }
        for (const Track& track : project_.tracks) {
            if (track.solo) fail("freeze source context does not support active solo routing", {track.id});
        }
        addPreTrack(target->id);

        // Walk signal dependencies backwards from every required pre-fader tap.
        while (!pendingPreTracks_.empty()) {
            const Id currentId = std::move(pendingPreTracks_.back());
            pendingPreTracks_.pop_back();
            const Track* current = findTrack(currentId);
            if (current == nullptr) continue;
            if (currentId != targetId_ &&
                (current->kind == TrackKind::master || current->kind == TrackKind::reference)) {
                fail("master/reference tracks are unsupported freeze dependencies", {currentId});
                continue;
            }
            if (stopAtFrozenDependency(*current)) continue;
            validateTrackChain(*current);
            if (!failureReason_.empty()) continue;

            for (const Track& source : project_.tracks) {
                if (source.id == currentId || source.kind == TrackKind::master) continue;
                if (source.outputId == currentId) {
                    addRoute({source.id, currentId, {}, "track_output", 1.0, false, true});
                    addPreTrack(source.id);
                    markPostSignal(source.id);
                }
                for (const Send& send : source.sends) {
                    if (send.targetTrackId != currentId) continue;
                    if (send.sidechain && !hasSidechainConsumer(*current)) continue;
                    if (!validStableReference(send.id)) {
                        fail("incoming route has no stable ID", {source.id, currentId});
                        continue;
                    }
                    addRoute({source.id, currentId, send.id,
                              send.sidechain ? "sidechain_send" : "audio_send",
                              send.gain, send.preFader, !send.preFader});
                    addPreTrack(source.id);
                    if (!send.preFader) markPostSignal(source.id);
                }
            }

            // A sidechain on a device reads the source track's selected pre/post
            // tap; it is not a normal audio routing edge.
            for (const Id& deviceId : current->deviceIds) {
                const Device* device = findDevice(deviceId);
                if (device == nullptr || device->sidechainTrackId.empty() ||
                    !consumesSidechain(*device)) continue;
                if (device->sidechainTrackId == currentId) {
                    fail("self-referential device sidechain is unsupported", {currentId, deviceId});
                    continue;
                }
                addRoute({device->sidechainTrackId, currentId, deviceId,
                          "device_sidechain", 1.0, device->sidechainPreFader,
                          !device->sidechainPreFader});
                addPreTrack(device->sidechainTrackId);
                if (!device->sidechainPreFader) markPostSignal(device->sidechainTrackId);
            }

            // Sampler pad lanes are direct independent inputs to their target
            // bus, not part of the source track's own pre-fader chain.
            for (const Device& device : project_.devices) {
                for (const SamplePad& pad : device.pads) {
                    if (pad.outputTrackId != currentId) continue;
                    const Id owner = uniqueDeviceOwner(device.id);
                    if (owner.empty()) {
                        fail("sampler pad lane source has no stable owner", {device.id, pad.id});
                        continue;
                    }
                    if (current->kind != TrackKind::bus) {
                        fail("sampler pad lane destination is not a bus", {currentId, device.id, pad.id});
                        continue;
                    }
                    if (owner == currentId) {
                        fail("self-referential sampler pad routing is unsupported", {currentId, device.id, pad.id});
                        continue;
                    }
                    addLaneTrack(owner, device.id);
                    padRoutes_.push_back({owner, currentId, device.id, pad.id});
                }
            }
        }

        // Any selected-track pad lane leaves the captured <track>/pre boundary
        // and cannot be reproduced by the single frozen stereo asset.
        for (const Id& deviceId : trackDeviceChain(targetId_)) {
            const Device* device = findDevice(deviceId);
            if (device == nullptr) continue;
            for (const SamplePad& pad : device->pads) {
                if (!pad.outputTrackId.empty()) {
                    fail("selected track has an independent sampler pad output lane",
                         {targetId_, device->id, pad.id, pad.outputTrackId});
                }
            }
        }

        // Global modulation is a scalar output, not part of the frozen stereo
        // tap. Do not silently sever a selected track's external consumers.
        const std::vector<Id> targetDeviceChain = trackDeviceChain(targetId_);
        const std::set<Id> targetDevices(targetDeviceChain.begin(), targetDeviceChain.end());
        for (const Modulation& modulation : project_.modulations) {
            if (!targetDevices.contains(modulation.sourceDeviceId)) continue;
            if (!targetDevices.contains(modulation.target.deviceId)) {
                fail("selected track has unsupported external scalar modulation fan-out",
                     {targetId_, modulation.sourceDeviceId, modulation.target.deviceId});
            }
        }

        // Include every modulation producer needed by a relevant parameter. Its
        // source device's owning track is a full pre-fader dependency because a
        // global scalar may be derived from that device's processed input.
        bool expanded = true;
        while (expanded && failureReason_.empty()) {
            expanded = false;
            const std::set<Id> currentlyNeeded = neededDevices();
            for (const Modulation& modulation : project_.modulations) {
                if (!currentlyNeeded.contains(modulation.target.deviceId)) continue;
                const Device* source = findDevice(modulation.sourceDeviceId);
                if (source == nullptr) {
                    fail("modulation references a missing source device", {modulation.id, modulation.sourceDeviceId});
                    continue;
                }
                const Id owner = uniqueDeviceOwner(source->id);
                if (owner.empty()) {
                    fail("modulation source has no unique owning track", {modulation.id, source->id});
                    continue;
                }
                const Track* sourceOwner = findTrack(owner);
                if (sourceOwner != nullptr && owner != targetId_ && sourceOwner->preFaderFreeze) {
                    (void)stopAtFrozenDependency(*sourceOwner);
                    fail("frozen dependency cannot provide a live scalar modulation source",
                         {owner, source->id, modulation.id});
                    continue;
                }
                addModulation(modulation);
                addBlockedParameter(modulation.target);
                if (addPreTrack(owner)) expanded = true;
            }
            while (!pendingPreTracks_.empty()) {
                expanded = true;
                const Id currentId = std::move(pendingPreTracks_.back());
                pendingPreTracks_.pop_back();
                const Track* current = findTrack(currentId);
                if (current == nullptr) continue;
                if (currentId != targetId_ &&
                    (current->kind == TrackKind::master || current->kind == TrackKind::reference)) {
                    fail("master/reference tracks are unsupported freeze dependencies", {currentId});
                    continue;
                }
                if (stopAtFrozenDependency(*current)) continue;
                validateTrackChain(*current);
                if (!failureReason_.empty()) continue;
                for (const Track& source : project_.tracks) {
                    if (source.id == currentId || source.kind == TrackKind::master) continue;
                    if (source.outputId == currentId) {
                        addRoute({source.id, currentId, {}, "track_output", 1.0, false, true});
                        addPreTrack(source.id);
                        markPostSignal(source.id);
                    }
                    for (const Send& send : source.sends) {
                        if (send.targetTrackId != currentId) continue;
                        if (send.sidechain && !hasSidechainConsumer(*current)) continue;
                        if (!validStableReference(send.id)) {
                            fail("incoming route has no stable ID", {source.id, currentId});
                            continue;
                        }
                        addRoute({source.id, currentId, send.id,
                                  send.sidechain ? "sidechain_send" : "audio_send",
                                  send.gain, send.preFader, !send.preFader});
                        addPreTrack(source.id);
                        if (!send.preFader) markPostSignal(source.id);
                    }
                }
                for (const Id& deviceId : current->deviceIds) {
                    const Device* device = findDevice(deviceId);
                    if (device == nullptr || device->sidechainTrackId.empty() ||
                        !consumesSidechain(*device)) continue;
                    if (device->sidechainTrackId == currentId) {
                        fail("self-referential device sidechain is unsupported", {currentId, deviceId});
                        continue;
                    }
                    addRoute({device->sidechainTrackId, currentId, deviceId,
                              "device_sidechain", 1.0, device->sidechainPreFader,
                              !device->sidechainPreFader});
                    addPreTrack(device->sidechainTrackId);
                    if (!device->sidechainPreFader) markPostSignal(device->sidechainTrackId);
                }
                for (const Device& device : project_.devices) {
                    for (const SamplePad& pad : device.pads) {
                        if (pad.outputTrackId != currentId) continue;
                        const Id owner = uniqueDeviceOwner(device.id);
                        if (owner.empty()) {
                            fail("sampler pad lane source has no stable owner", {device.id, pad.id});
                            continue;
                        }
                        if (current->kind != TrackKind::bus) {
                            fail("sampler pad lane destination is not a bus", {currentId, device.id, pad.id});
                            continue;
                        }
                        if (owner == currentId) {
                            fail("self-referential sampler pad routing is unsupported", {currentId, device.id, pad.id});
                            continue;
                        }
                        addLaneTrack(owner, device.id);
                        padRoutes_.push_back({owner, currentId, device.id, pad.id});
                    }
                }
            }
        }
        if (failureReason_.empty()) validateDependencyGraphAcyclic();

        // Automation and modulation consumers are locked by stable live address.
        const std::set<Id> finalDevices = neededDevices();
        for (const Automation& automation : project_.automation) {
            if (!finalDevices.contains(automation.target.deviceId)) continue;
            const Device* device = findDevice(automation.target.deviceId);
            if (device == nullptr) {
                fail("automation references a missing source device", {automation.id, automation.target.deviceId});
                continue;
            }
            if (automation.interpolation != "linear" && automation.interpolation != "cubic" &&
                automation.interpolation != "step" && automation.interpolation != "hold") {
                fail("source automation uses an unsupported interpolation",
                     {automation.id, automation.target.deviceId});
                continue;
            }
            addAutomation(automation);
            addBlockedParameter(automation.target);
        }
        for (const Modulation& modulation : project_.modulations) {
            if (finalDevices.contains(modulation.target.deviceId)) {
                addModulation(modulation);
                addBlockedParameter(modulation.target);
            }
        }

        // Pull event/material references for every track whose signal or pad lane
        // contributes to the closure, then build the canonical input document.
        if (failureReason_.empty()) collectClipReferences();
        if (failureReason_.empty()) collectDeviceReferences();
        if (failureReason_.empty()) {
            try {
                buildClosureJson();
            } catch (const std::exception&) {
                fail("dependency values cannot be normalized", {std::string(targetId_)});
            }
        }
        return finish();
    }

    const Json& canonicalInputs() const noexcept { return canonical_; }

private:
    const Track* findTrack(std::string_view id) {
        if (!validStableReference(id)) {
            fail("dependency track reference is missing or invalid", {std::string(id)});
            return nullptr;
        }
        const auto it = tracks_.find(id);
        if (it == tracks_.end() || it->second.size() != 1U) {
            fail(it == tracks_.end() ? "dependency references a missing track" : "dependency track ID is ambiguous", {std::string(id)});
            return nullptr;
        }
        return it->second.front();
    }

    const Device* findDevice(std::string_view id) {
        if (!validStableReference(id)) {
            fail("dependency device reference is missing or invalid", {std::string(id)});
            return nullptr;
        }
        const auto it = devices_.find(id);
        if (it == devices_.end() || it->second.size() != 1U) {
            fail(it == devices_.end() ? "dependency references a missing device" : "dependency device ID is ambiguous", {std::string(id)});
            return nullptr;
        }
        return it->second.front();
    }

    const Asset* findAsset(std::string_view id) {
        if (!validStableReference(id)) {
            fail("dependency asset reference is missing or invalid", {std::string(id)});
            return nullptr;
        }
        const auto it = assets_.find(id);
        if (it == assets_.end() || it->second.size() != 1U) {
            fail(it == assets_.end() ? "dependency references a missing asset" : "dependency asset ID is ambiguous", {std::string(id)});
            return nullptr;
        }
        return it->second.front();
    }

    const Pattern* findPattern(std::string_view id) {
        if (!validStableReference(id)) {
            fail("dependency pattern reference is missing or invalid", {std::string(id)});
            return nullptr;
        }
        const auto it = patterns_.find(id);
        if (it == patterns_.end() || it->second.size() != 1U) {
            fail(it == patterns_.end() ? "dependency references a missing pattern" : "dependency pattern ID is ambiguous", {std::string(id)});
            return nullptr;
        }
        return it->second.front();
    }

    Id uniqueDeviceOwner(std::string_view deviceId) {
        if (!validStableReference(deviceId)) {
            fail("dependency device owner reference is missing or invalid", {std::string(deviceId)});
            return {};
        }
        const auto it = deviceOwners_.find(deviceId);
        if (it == deviceOwners_.end() || it->second.empty()) return {};
        if (it->second.size() != 1U) {
            fail("dependency device has multiple owning tracks", {std::string(deviceId)});
            return {};
        }
        return it->second.front();
    }

    bool addPreTrack(const Id& id) {
        const Track* track = findTrack(id);
        if (track == nullptr) return false;
        if (preTracks_.insert(id).second) {
            sourceTracks_.insert(id);
            pendingPreTracks_.push_back(id);
            return true;
        }
        return false;
    }

    bool stopAtFrozenDependency(const Track& track) {
        if (track.id == targetId_ || !track.preFaderFreeze) return false;
        if (!checkedFrozenTracks_.insert(track.id).second) return true;
        const FreezeBindingStatus checked = checkFreezeBinding(
            project_, track.id, *track.preFaderFreeze);
        if (!checked.current) {
            std::vector<Id> ids{track.id, track.preFaderFreeze->assetId};
            ids.insert(ids.end(), checked.failureIds.begin(), checked.failureIds.end());
            fail("upstream frozen dependency is stale or unavailable", std::move(ids));
        } else {
            frozenTracks_.insert(track.id);
            requiredAssets_.insert(track.preFaderFreeze->assetId);
        }
        return true;
    }

    void addLaneTrack(const Id& id, const Id& deviceId) {
        const Track* track = findTrack(id);
        if (track == nullptr) return;
        if (track->preFaderFreeze && id != targetId_) {
            (void)stopAtFrozenDependency(*track);
            fail("frozen dependency cannot provide an independent sampler pad lane",
                 {id, deviceId, track->preFaderFreeze->assetId});
            return;
        }
        sourceTracks_.insert(id);
        laneDevices_[id].insert(deviceId);
    }

    void markPostSignal(const Id& id) { postTracks_.insert(id); }

    void validateTrackChain(const Track& track) {
        std::set<Id> unique;
        for (const Id& deviceId : track.deviceIds) {
            if (!unique.insert(deviceId).second) {
                fail("track device chain contains a duplicate stable reference", {track.id, deviceId});
                continue;
            }
            const Device* device = findDevice(deviceId);
            if (device == nullptr) continue;
            const Id owner = uniqueDeviceOwner(deviceId);
            if (owner != track.id)
                fail("track device reference has no unique matching owner", {track.id, deviceId});
        }
    }

    void addRoute(RouteDependency route) {
        for (const RouteDependency& existing : routes_) {
            if (existing.source == route.source && existing.target == route.target &&
                existing.routeId == route.routeId && existing.kind == route.kind) {
                if (existing.gain != route.gain || existing.preFader != route.preFader ||
                    existing.postSignal != route.postSignal)
                    fail("incoming route stable ID is ambiguous",
                         {route.source, route.target, route.routeId});
                return;
            }
        }
        routes_.push_back(std::move(route));
    }

    void validateDependencyGraphAcyclic() {
        std::map<Id, std::size_t, std::less<>> incoming;
        std::map<Id, std::vector<Id>, std::less<>> outgoing;
        for (const Id& id : sourceTracks_) incoming.emplace(id, 0U);
        auto addEdge = [&](const Id& source, const Id& target) {
            if (!incoming.contains(source) || !incoming.contains(target)) return;
            outgoing[source].push_back(target);
            ++incoming[target];
        };
        for (const RouteDependency& route : routes_) addEdge(route.source, route.target);
        for (const PadRoute& route : padRoutes_) addEdge(route.source, route.target);
        // Modulation is also a dependency edge; cycles can cross track boundaries
        // even when the audio routing graph itself is acyclic.
        for (const Modulation* modulation : modulations_) {
            const Id source = uniqueDeviceOwner(modulation->sourceDeviceId);
            const Id target = uniqueDeviceOwner(modulation->target.deviceId);
            if (source.empty() || target.empty() || source == target) continue;
            addEdge(source, target);
        }

        std::set<Id> ready;
        for (const auto& [id, count] : incoming) if (count == 0U) ready.insert(id);
        std::size_t processed = 0;
        while (!ready.empty()) {
            const Id source = *ready.begin();
            ready.erase(ready.begin());
            ++processed;
            const auto edges = outgoing.find(source);
            if (edges == outgoing.end()) continue;
            for (const Id& target : edges->second) {
                auto found = incoming.find(target);
                if (found != incoming.end() && --found->second == 0U) ready.insert(target);
            }
        }
        if (processed != incoming.size()) {
            std::vector<Id> cycleIds;
            for (const auto& [id, count] : incoming) if (count != 0U) cycleIds.push_back(id);
            fail("pre-fader dependency routing contains a cycle", std::move(cycleIds));
        }
    }
    bool hasSidechainConsumer(const Track& track) {
        for (const Id& id : track.deviceIds) {
            const Device* device = findDevice(id);
            if (device != nullptr && consumesSidechain(*device)) return true;
        }
        return false;
    }

    void addModulation(const Modulation& modulation) {
        if (!validStableReference(modulation.id) ||
            !validStableReference(modulation.sourcePort)) {
            fail("source modulation has an incomplete stable reference",
                 {modulation.id, modulation.sourceDeviceId});
            return;
        }
        if (modulation.mapping != "linear" && modulation.mapping != "unipolar" &&
            modulation.mapping != "exponential" && modulation.mapping != "octave" &&
            modulation.mapping != "octaves" && modulation.mapping != "bipolar_linear") {
            fail("source modulation uses an unsupported mapping",
                 {modulation.id, modulation.sourceDeviceId});
            return;
        }
        const auto found = std::find_if(modulations_.begin(), modulations_.end(), [&](const Modulation* existing) {
            return existing->id == modulation.id;
        });
        if (found == modulations_.end()) modulations_.push_back(&modulation);
        else if (*found != &modulation)
            fail("source modulation has a duplicate stable ID", {modulation.id, modulation.sourceDeviceId});
    }

    void addAutomation(const Automation& automation) {
        const auto found = std::find_if(automations_.begin(), automations_.end(), [&](const Automation* existing) {
            return existing->target == automation.target;
        });
        if (found == automations_.end()) automations_.push_back(&automation);
        else if (*found != &automation)
            fail("multiple automation lanes target one source parameter",
                 {automation.id, automation.target.deviceId});
    }
    void addBlockedParameter(const ParameterAddress& address) {
        if (!validStableReference(address.deviceId) ||
            !validStableReference(address.key)) {
            fail("dependency contains an incomplete or invalid live parameter address",
                 {address.deviceId});
            return;
        }
        blockedParameters_.insert(address);

    }
    std::vector<Id> trackDeviceChain(std::string_view trackId) {
        const Track* track = findTrack(trackId);
        return track == nullptr ? std::vector<Id>{} : track->deviceIds;
    }

    std::set<Id> neededDevices() {
        std::set<Id> result;
        for (const Id& trackId : preTracks_) {
            if (frozenTracks_.contains(trackId)) continue;
            const Track* track = findTrack(trackId);
            if (track != nullptr) result.insert(track->deviceIds.begin(), track->deviceIds.end());
        }
        for (const auto& [trackId, deviceIds] : laneDevices_) {
            (void)trackId;
            result.insert(deviceIds.begin(), deviceIds.end());
        }
        return result;
    }

    void collectClipReferences() {
        std::set<Id> neededPatterns;
        std::set<Id> neededAssets;
        std::set<Id> seenClipIds;
        for (const Clip& clip : project_.clips) {
            if (frozenTracks_.contains(clip.trackId)) continue;
            if (!sourceTracks_.contains(clip.trackId)) continue;
            if (!validStableReference(clip.id) || !seenClipIds.insert(clip.id).second) {
                fail("source clip has a missing or duplicate stable ID", {clip.trackId, clip.id});
                continue;
            }
            if (!clip.assetId.empty() && !clip.patternId.empty()) {
                fail("source clip ambiguously references both audio and pattern material", {clip.id});
                continue;
            }
            if (!clip.assetId.empty()) neededAssets.insert(clip.assetId);
            else if (!clip.patternId.empty()) neededPatterns.insert(clip.patternId);
            else {
                fail("source clip has no stable audio or pattern reference", {clip.id});
                continue;
            }
            sourceClips_.push_back(&clip);
        }
        for (const Id& patternId : neededPatterns) {
            const Pattern* pattern = findPattern(patternId);
            if (pattern == nullptr) continue;
            if (!validStableReference(pattern->id)) fail("source pattern has no stable ID", {patternId});
            std::set<Id> noteIds;
            for (const Note& note : pattern->notes) {
                if (!validStableReference(note.id) || !noteIds.insert(note.id).second)
                    fail("source pattern contains a missing or duplicate note ID", {pattern->id, note.id});
            }
            std::set<Id> controlIds;
            for (const MidiControlPoint& control : pattern->midiControls) {
                if (!validStableReference(control.id) || !controlIds.insert(control.id).second)
                    fail("source pattern contains a missing or duplicate MIDI-control ID", {pattern->id, control.id});
            }
            sourcePatterns_.push_back(pattern);
        }
        for (const Id& assetId : neededAssets) {
            const Asset* asset = findAsset(assetId);
            if (asset != nullptr) requiredAssets_.insert(assetId);
        }
    }

    void collectDeviceReferences() {
        const std::set<Id> deviceSet = neededDevices();
        for (const Id& deviceId : deviceSet) {
            const Device* device = findDevice(deviceId);
            if (device == nullptr) continue;
            if (device->id.empty() || device->kind.empty()) {
                fail("source device has a missing stable ID or algorithm kind", {deviceId});
                continue;
            }
            if (!validFreezeDeviceKind(device->kind)) {
                fail("source device kind is unsupported for freeze", {device->id});
                continue;
            }
            if (!validFreezeDeviceVersion(*device)) {
                fail("source device algorithm version is unsupported for freeze", {device->id});
                continue;
            }
            if (device->kind == "external") {
                try {
                    if (!device->external) throw std::invalid_argument("external binding is missing");
                    validateExternalBinding(*device->external);
                } catch (const std::exception&) {
                    fail("source external binding is invalid or incomplete", {device->id});
                    continue;
                }
            }
            if (device->kind == "modular") {
                try {
                    (void)modularPatchValue(*device);
                } catch (const std::exception&) {
                    fail("source modular patch is invalid or cannot be normalized", {device->id});
                    continue;
                }
            }
            for (const auto& [key, value] : device->parameters) {
                if (key.empty() || !std::isfinite(value)) {
                    fail("source device has an invalid parameter", {device->id});
                    continue;
                }
                addBlockedParameter({device->id, key});
            }
            // Sparse snapshots still expose catalog defaults to live gestures and edits.
            for (const ParamSpec& parameter : catalog_parameters(device->kind))
                addBlockedParameter({device->id, parameter.key});
            const Id owner = uniqueDeviceOwner(deviceId);
            const bool preOwner = preTracks_.contains(owner);
            const bool laneOnly = !preOwner && laneDevices_[owner].contains(deviceId);

            if (consumesSidechain(*device) && !device->sidechainTrackId.empty())
                (void)findTrack(device->sidechainTrackId);
            if (device->kind == "sampler" || device->kind == "drums") {
                // Pad outputs share this rack's voice pool and choke groups, so
                // even pads routed elsewhere can affect included lane audio.
                std::set<Id> usedPadIds;
                for (const SamplePad& pad : device->pads) {
                    const bool chainPad = preOwner && pad.outputTrackId.empty();
                    const bool routedToClosure = std::any_of(
                        padRoutes_.begin(), padRoutes_.end(), [&](const PadRoute& route) {
                            return route.source == owner && route.device == deviceId &&
                                   route.pad == pad.id;
                        });
                    if (legacyPadScope_ && !chainPad && !routedToClosure) continue;
                    if (!validStableReference(pad.id) || !usedPadIds.insert(pad.id).second)
                        fail("source sampler has a missing or duplicate pad ID", {device->id, pad.id});
                    usedPads_[deviceId].push_back(&pad);
                    if (pad.assetId.empty()) {
                        fail("source sampler pad has no stable asset reference", {device->id, pad.id});
                    } else {
                        requiredAssets_.insert(pad.assetId);
                    }
                }
            } else {
                for (const Id& assetId : device->assetIds) {
                    if (assetId.empty()) {
                        fail("source device has an empty asset reference", {device->id});
                        continue;
                    }
                    requiredAssets_.insert(assetId);
                }
            }
            if (laneOnly && usedPads_[deviceId].empty()) {
                fail("sampler lane dependency has no routed pad definition", {owner, deviceId});
            }
        }
        for (const Id& assetId : requiredAssets_) (void)findAsset(assetId);
        for (const Id& assetId : requiredAssets_) {
            const Asset* asset = findAsset(assetId);
            if (asset != nullptr && asset->contentHash.empty())
                fail("source asset has no stable content hash", {assetId});
        }
    }

    Json patternJson(const Pattern& pattern) {
        Json notes = Json::array();
        std::vector<const Note*> orderedNotes;
        for (const Note& note : pattern.notes) orderedNotes.push_back(&note);
        std::sort(orderedNotes.begin(), orderedNotes.end(), [](const Note* lhs, const Note* rhs) {
            return lhs->id < rhs->id;
        });
        for (const Note* note : orderedNotes) notes.push_back(noteValue(*note));
        Json controls = Json::array();
        // MIDI-control iteration order is meaningful for same-frame ordered
        // controls, matching Engine::buildEventsAndClips stable scheduling.
        for (const MidiControlPoint& control : pattern.midiControls) controls.push_back(midiControlValue(control));
        return Json{{"id", pattern.id}, {"loop_duration", timeValue(pattern.loopDuration)},
                    {"notes", std::move(notes)}, {"midi_controls", std::move(controls)}};
    }

    Json deviceJson(const Device& device) {
        Json parameters = Json::object();
        for (const auto& [key, value] : device.parameters) parameters[key] = finiteNumber(value);
        Json assets = Json::array();
        const bool sampler = device.kind == "sampler" || device.kind == "drums";
        if (!sampler) for (const Id& id : device.assetIds) assets.push_back(id);

        Json pads = Json::array();
        const auto foundPads = usedPads_.find(device.id);
        if (foundPads != usedPads_.end()) {
            std::vector<const SamplePad*> orderedPads = foundPads->second;
            std::sort(orderedPads.begin(), orderedPads.end(), [](const SamplePad* lhs, const SamplePad* rhs) {
                return lhs->id < rhs->id;
            });
            for (const SamplePad* pad : orderedPads) {
                const bool routeIncluded = !legacyPadScope_ ||
                    std::any_of(padRoutes_.begin(), padRoutes_.end(), [&](const PadRoute& route) {
                        return route.device == device.id && route.pad == pad->id;
                    });
                pads.push_back(padValue(*pad, routeIncluded));
            }
        }
        // Preserve the M2 canonical device shape for every legacy kind.
        // Modular signal data and external inert identity extend the digest.
        Json result{{"id", device.id}, {"kind", device.kind},
                    {"algorithm_version", device.algorithmVersion}, {"seed", device.seed},
                    {"parameters", std::move(parameters)}, {"asset_ids", std::move(assets)},
                    {"pads", std::move(pads)},
                    {"sidechain_track_id", consumesSidechain(device) ? device.sidechainTrackId : Id{}},
                    {"sidechain_pre_fader", consumesSidechain(device) &&
                                                  !device.sidechainTrackId.empty() && device.sidechainPreFader}};
        if (device.kind == "modular") result["modular_patch"] = modularPatchValue(device);
        if (device.kind == "external" && device.external)
            result["external"] = externalBindingToJson(*device.external);
        return result;
    }

    void buildClosureJson() {
        Json root = Json::object();
        root["target_track_id"] = targetId_;
        root["project_sample_rate"] = project_.sampleRate;
        Json tempo = Json::array();
        for (const TempoPoint& point : project_.tempoMap) tempo.push_back(tempoValue(point));
        Json meter = Json::array();
        for (const TimeSignaturePoint& point : project_.timeSignatureMap) meter.push_back(meterValue(point));
        root["tempo_map"] = std::move(tempo);
        root["time_signature_map"] = std::move(meter);

        Json tracks = Json::array();
        for (const Id& trackId : sourceTracks_) {
            const Track* track = findTrack(trackId);
            if (track == nullptr) continue;
            const bool fullPre = preTracks_.contains(trackId);
            Json entry{{"id", track->id}, {"kind", static_cast<int>(track->kind)},
                       {"enabled", track->enabled}, {"pre_fader_source", fullPre}};
            if (trackId != targetId_) entry["order"] = track->order;
            if (frozenTracks_.contains(trackId) && track->preFaderFreeze) {
                const TrackFreeze& binding = *track->preFaderFreeze;
                entry["pre_fader_freeze"] = Json{
                    {"schema_version", binding.schemaVersion},
                    {"algorithm_version", binding.algorithmVersion},
                    {"asset_id", binding.assetId},
                    {"content_hash", normalizedHash(binding.contentHash)},
                    {"dependency_hash", normalizedHash(binding.dependencyHash)},
                    {"sample_rate", binding.sampleRate}, {"seed", binding.seed},
                    {"program_end_frame", binding.programEndFrame},
                    {"tail_frames", binding.tailFrames}, {"tail_truncated", binding.tailTruncated}};
            }
            if (fullPre) {
                if (!frozenTracks_.contains(trackId)) entry["device_chain"] = track->deviceIds;
            } else {
                entry["muted"] = track->muted; // pad-lane output is mute-gated, but not fader/pan-gated.
                Json laneDeviceIds = Json::array();
                const auto lanes = laneDevices_.find(trackId);
                if (lanes != laneDevices_.end()) for (const Id& deviceId : lanes->second) laneDeviceIds.push_back(deviceId);
                entry["lane_devices"] = std::move(laneDeviceIds);
            }
            if (trackId != targetId_ && postTracks_.contains(trackId)) {
                entry["post_signal"] = Json{{"fader_db", finiteNumber(track->faderDb)},
                                            {"pan", finiteNumber(track->pan)},
                                            {"muted", track->muted}};
            }
            tracks.push_back(std::move(entry));
        }
        root["tracks"] = std::move(tracks);

        Json routes = Json::array();
        std::sort(routes_.begin(), routes_.end(), [](const RouteDependency& lhs, const RouteDependency& rhs) {
            return std::tie(lhs.target, lhs.source, lhs.kind, lhs.routeId) <
                   std::tie(rhs.target, rhs.source, rhs.kind, rhs.routeId);
        });
        for (const RouteDependency& route : routes_) {
            routes.push_back(Json{{"source", route.source}, {"target", route.target},
                                  {"route_id", route.routeId}, {"kind", route.kind},
                                  {"gain", finiteNumber(route.gain)}, {"pre_fader", route.preFader},
                                  {"post_signal", route.postSignal}});
        }
        root["incoming_routes"] = std::move(routes);

        Json devices = Json::array();
        const std::set<Id> deviceSet = neededDevices();
        for (const Id& deviceId : deviceSet) {
            const Device* device = findDevice(deviceId);
            if (device != nullptr) devices.push_back(deviceJson(*device));
        }
        root["devices"] = std::move(devices);

        std::sort(sourceClips_.begin(), sourceClips_.end(), [](const Clip* lhs, const Clip* rhs) {
            return lhs->id < rhs->id;
        });
        Json clips = Json::array();
        for (const Clip* clip : sourceClips_) clips.push_back(clipValue(*clip));
        root["clips"] = std::move(clips);

        std::sort(sourcePatterns_.begin(), sourcePatterns_.end(), [](const Pattern* lhs, const Pattern* rhs) {
            return lhs->id < rhs->id;
        });
        Json patterns = Json::array();
        for (const Pattern* pattern : sourcePatterns_) patterns.push_back(patternJson(*pattern));
        root["patterns"] = std::move(patterns);

        std::sort(automations_.begin(), automations_.end(), [](const Automation* lhs, const Automation* rhs) {
            return lhs->target < rhs->target;
        });
        Json automation = Json::array();
        for (const Automation* lane : automations_) {
            Json points = Json::array();
            for (const AutomationPoint& point : lane->points)
                points.push_back(Json{{"at", timeValue(point.at)}, {"value", finiteNumber(point.value)}});
            automation.push_back(Json{{"target", Json{{"device_id", lane->target.deviceId}, {"key", lane->target.key}}},
                                      {"interpolation", lane->interpolation}, {"points", std::move(points)}});
        }
        root["automation"] = std::move(automation);

        std::sort(modulations_.begin(), modulations_.end(), [](const Modulation* lhs, const Modulation* rhs) {
            return lhs->id < rhs->id;
        });
        Json modulations = Json::array();
        for (const Modulation* item : modulations_) {
            modulations.push_back(Json{{"id", item->id}, {"source_device_id", item->sourceDeviceId},
                                       {"source_port", item->sourcePort},
                                       {"target", Json{{"device_id", item->target.deviceId}, {"key", item->target.key}}},
                                       {"amount", finiteNumber(item->amount)}, {"bipolar", item->bipolar},
                                       {"mapping", item->mapping}});
        }
        root["modulations"] = std::move(modulations);

        Json assets = Json::array();
        for (const Id& assetId : requiredAssets_) {
            const Asset* asset = findAsset(assetId);
            if (asset != nullptr) assets.push_back(assetValue(*asset));
        }
        root["assets"] = std::move(assets);
        canonical_ = std::move(root);
    }

    void fail(std::string reason, std::vector<Id> ids) {
        if (failureReason_.empty()) failureReason_ = std::move(reason);
        for (Id& id : ids) if (!id.empty()) failureIds_.insert(std::move(id));
    }

    FreezeDependencyClosure finish() {
        FreezeDependencyClosure result;
        if (!failureReason_.empty()) {
            result.failureReason = std::move(failureReason_);
            result.failureIds.assign(failureIds_.begin(), failureIds_.end());
            result.sourceTrackIds.assign(sourceTracks_.begin(), sourceTracks_.end());
            result.blockedLiveParameterAddresses.assign(blockedParameters_.begin(), blockedParameters_.end());
            return result;
        }
        result.supported = !canonical_.is_null();
        if (!result.supported) {
            result.failureReason = "dependency closure could not be built";
            result.failureIds.push_back(std::string(targetId_));
        }
        result.sourceTrackIds.assign(sourceTracks_.begin(), sourceTracks_.end());
        result.blockedLiveParameterAddresses.assign(blockedParameters_.begin(), blockedParameters_.end());
        return result;
    }

    const Project& project_;
    std::string targetId_;
    bool legacyPadScope_{false};
    std::map<Id, std::vector<const Track*>, std::less<>> tracks_;
    std::map<Id, std::vector<const Device*>, std::less<>> devices_;
    std::map<Id, std::vector<const Pattern*>, std::less<>> patterns_;
    std::map<Id, std::vector<const Asset*>, std::less<>> assets_;
    std::map<Id, std::vector<Id>, std::less<>> deviceOwners_;
    std::set<Id> preTracks_;
    std::set<Id> postTracks_;
    std::map<Id, std::set<Id>, std::less<>> laneDevices_;
    std::set<Id> sourceTracks_;
    std::vector<Id> pendingPreTracks_;
    std::vector<RouteDependency> routes_;
    struct PadRoute { Id source; Id target; Id device; Id pad; };
    std::vector<PadRoute> padRoutes_;
    std::set<Id> frozenTracks_;
    std::set<Id> checkedFrozenTracks_;
    std::vector<const Clip*> sourceClips_;
    std::vector<const Pattern*> sourcePatterns_;
    std::map<Id, std::vector<const SamplePad*>, std::less<>> usedPads_;
    std::set<Id> requiredAssets_;
    std::vector<const Automation*> automations_;
    std::vector<const Modulation*> modulations_;
    std::set<ParameterAddress> blockedParameters_;
    std::string failureReason_;
    std::set<Id> failureIds_;
    Json canonical_;
};

FreezeBindingStatus failedStatus(std::string reason, std::vector<Id> ids = {}) {
    FreezeBindingStatus status;
    status.reason = std::move(reason);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    status.failureIds = std::move(ids);
    return status;
}

} // namespace

FreezeDependencyClosure deriveFreezeDependencyClosure(const Project& project,
                                                       std::string_view targetTrackId) {
    DependencyAnalyzer analyzer(project, targetTrackId);
    return analyzer.analyze();
}

FreezeCandidateInputs computeFreezeCandidateInputs(const Project& project,
                                                    std::string_view targetTrackId,
                                                    std::uint32_t algorithmVersion,
                                                    std::uint64_t renderSeed,
                                                    std::uint32_t dependencySchemaVersion) {
    FreezeCandidateInputs result;
    if (dependencySchemaVersion != legacyTrackFreezeSchemaVersion &&
        dependencySchemaVersion != currentTrackFreezeSchemaVersion) {
        result.closure.failureReason = "unsupported freeze dependency schema version";
        result.closure.failureIds = {std::string(targetTrackId)};
        return result;
    }
    DependencyAnalyzer analyzer(project, targetTrackId,
        dependencySchemaVersion == legacyTrackFreezeSchemaVersion);
    result.closure = analyzer.analyze();
    if (!result.closure.supported) return result;
    if (algorithmVersion == 0U) {
        result.closure.supported = false;
        result.closure.failureReason = "freeze algorithm version must be nonzero";
        result.closure.failureIds = {std::string(targetTrackId)};
        return result;
    }
    try {
        Json inputs{{"dependency_schema", dependencySchemaVersion},
                    {"algorithm_version", algorithmVersion},
                    {"render_seed", renderSeed}, {"source", analyzer.canonicalInputs()}};
        result.dependencyHash = sha256(inputs.dump(-1, ' ', false, Json::error_handler_t::strict));
    } catch (const std::exception&) {
        result.closure.supported = false;
        result.closure.failureReason = "freeze dependency inputs cannot be normalized";
        result.closure.failureIds = result.closure.sourceTrackIds;
        result.dependencyHash.clear();
    }
    return result;
}


bool requiresOriginalFreezeSources(const Project& project, std::uint32_t rate,
                                   std::uint64_t renderSeed,
                                   std::optional<std::uint64_t> exclusiveEnd,
                                   bool forceOriginalForFrozen) noexcept {
    for (const Track& track : project.tracks) {
        if (!track.preFaderFreeze) continue;
        const TrackFreeze& binding = *track.preFaderFreeze;
        if (forceOriginalForFrozen || binding.sampleRate != rate ||
            binding.seed != renderSeed ||
            (exclusiveEnd && *exclusiveEnd < binding.programEndFrame)) {
            return true;
        }
    }
    return false;
}
FreezeBindingStatus checkFreezeBinding(const Project& project,
                                        std::string_view targetTrackId,
                                        const TrackFreeze& binding) {
    static thread_local std::vector<std::pair<const Project*, Id>> activeChecks;
    const Id key(targetTrackId);
    if (std::find(activeChecks.begin(), activeChecks.end(),
                  std::pair<const Project*, Id>{&project, key}) != activeChecks.end()) {
        return failedStatus("cyclic frozen dependency bindings are unsupported", {key});
    }
    activeChecks.emplace_back(&project, key);
    struct CheckGuard {
        std::vector<std::pair<const Project*, Id>>& active;
        ~CheckGuard() { active.pop_back(); }
    } guard{activeChecks};

    FreezeBindingStatus status;
    auto failBinding = [&](std::string reason, std::vector<Id> ids) {
        status.current = false;
        status.reason = std::move(reason);
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
        status.failureIds = std::move(ids);
        return status;
    };
    if (binding.schemaVersion != legacyTrackFreezeSchemaVersion &&
        binding.schemaVersion != currentTrackFreezeSchemaVersion) {
        return failBinding("unsupported freeze binding schema", {std::string(targetTrackId)});
    }
    const FreezeCandidateInputs inputs = computeFreezeCandidateInputs(
        project, targetTrackId, binding.algorithmVersion, binding.seed,
        binding.schemaVersion);
    status.sourceTrackIds = inputs.closure.sourceTrackIds;
    status.blockedLiveParameterAddresses = inputs.closure.blockedLiveParameterAddresses;
    if (!inputs.closure.supported) {
        status.reason = inputs.closure.failureReason;
        status.failureIds = inputs.closure.failureIds;
        return status;
    }
    if (binding.algorithmVersion == 0U) return failBinding("unsupported freeze algorithm version", {std::string(targetTrackId)});
    if (binding.sampleRate == 0U || binding.sampleRate != project.sampleRate)
        return failBinding("frozen PCM sample rate does not match the project rate", {std::string(targetTrackId), binding.assetId});
    if (binding.assetId.empty() || binding.contentHash.empty() || binding.dependencyHash.empty())
        return failBinding("freeze binding is missing a stable asset or hash", {std::string(targetTrackId), binding.assetId});
    if (normalizedHash(inputs.dependencyHash) != normalizedHash(binding.dependencyHash)) {
        status.reason = "pre-fader freeze dependencies have changed";
        status.failureIds = status.sourceTrackIds;
        if (status.failureIds.empty()) status.failureIds.push_back(std::string(targetTrackId));
        return status;
    }

    const auto assetIndex = indexById(project.assets);
    const auto found = assetIndex.find(binding.assetId);
    if (found == assetIndex.end() || found->second.size() != 1U) {
        return failBinding("frozen asset metadata is missing or ambiguous", {std::string(targetTrackId), binding.assetId});
    }
    const Asset& asset = *found->second.front();
    if (normalizedHash(asset.contentHash) != normalizedHash(binding.contentHash))
        return failBinding("frozen asset content hash does not match its binding", {std::string(targetTrackId), binding.assetId});
    if (asset.sampleRate != binding.sampleRate || asset.channels != 2U)
        return failBinding("frozen asset metadata is not project-rate stereo PCM", {std::string(targetTrackId), binding.assetId});
    if (binding.tailFrames > std::numeric_limits<std::uint64_t>::max() - binding.programEndFrame ||
        asset.frames != binding.programEndFrame + binding.tailFrames)
        return failBinding("frozen asset frame bounds do not match its binding", {std::string(targetTrackId), binding.assetId});

    status.current = true;
    status.reason = "freeze dependency binding is current";
    return status;
}

FreezeBindingStatus checkFreezeBinding(const Project& project,
                                        std::string_view targetTrackId) {
    const auto tracks = indexById(project.tracks);
    const auto found = tracks.find(targetTrackId);
    if (found == tracks.end() || found->second.size() != 1U)
        return failedStatus(found == tracks.end() ? "freeze target track is missing" : "freeze target track ID is ambiguous",
                            {std::string(targetTrackId)});
    if (!found->second.front()->preFaderFreeze)
        return failedStatus("track has no pre-fader freeze binding", {std::string(targetTrackId)});
    return checkFreezeBinding(project, targetTrackId, *found->second.front()->preFaderFreeze);
}

} // namespace divisi
