// Physical tick n admits one input tag. A stage with arrival a consumes tag
// n-a; an intrinsic delay D emits n-a-D. Each producer runs exactly once.
// The final reader sees tag n-L at every public port, including probes.
namespace engine_detail {
bool PdcPlan::hasPerformanceSpace(
    std::span<const PerformanceEvent> events) const noexcept {
    if (events.empty()) return true;
    std::uint64_t oldest = performanceWrite;
    for (const auto& stage : stages) {
        if (stage.midi && stage.midi->head != kNoPerformance)
            oldest = std::min(oldest, stage.midi->head);
    }
    if (oldest > performanceWrite) return false;
    const std::uint64_t outstanding = performanceWrite - oldest;
    if (outstanding > performance.size()) return false;

    std::size_t incoming = 0;
    for (const auto& event : events) {
        if (!event.track || event.track.value >= tracks.size()) return false;
        if (tracks[event.track.value].hasPerformanceConsumer) ++incoming;
    }
    return incoming <= performance.size() - static_cast<std::size_t>(outstanding);
}
} // namespace engine_detail

bool Engine::Impl::buildPdc(std::string& error) {
    auto& plan = *pdc;
    auto& budget = plan.budget;
    budget.charge(tracks.size(), sizeof(PdcTrack));
    budget.charge(devices.size(), sizeof(PdcStage));
    budget.charge(parameters.size(), sizeof(PdcParameter) + sizeof(std::size_t));
    budget.charge(modulationSourceCount, sizeof(PdcHistory<float>));
    budget.charge(probes.size(), sizeof(PdcHistory<ProbeSample>));
    std::size_t ports = taps.size();
    for (const auto& device : devices) ports += device.laneOutput.size();
    budget.charge(ports, sizeof(PdcPort));
    plan.ports.resize(ports);
    plan.tracks.resize(tracks.size());
    plan.stages.resize(devices.size());
    plan.values.resize(parameters.size());
    plan.pendingValues.reserve(parameters.size());
    plan.sources.resize(modulationSourceCount);
    plan.probes.resize(probes.size());
    std::uint32_t midiDelay{};
    std::size_t nextLane = taps.size();
    auto connect = [&](std::size_t target, std::size_t port, double gain, bool detector) {
        // A frozen pre-fader stem already contains all of its routed inputs.
        // Its downstream arrival is zero, independent of their current latency.
        if (!tracks[target].processingEnabled || !plan.tracks[target].active ||
            !tracks[target].pdcNeedsInput || tracks[target].stats.frozen) return;
        auto& bus = plan.tracks[target];
        plan.ports[port].active = true;
        auto& arrival = detector ? bus.detectorInput : bus.input;
        arrival = std::max(arrival, plan.ports[port].arrival);
        budget.charge(2, sizeof(PdcInput)); // include geometric growth
        (detector ? bus.detectors : bus.inputs).push_back({port, gain});
    };
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        plan.tracks[i].active = tracks[i].pdcRequired;
        plan.tracks[i].complete = tracks[i].pdcComplete;
    }
    if (masterTapIndex < taps.size())
        plan.ports[masterTapIndex].active = tracks[masterTrack].pdcComplete;
    for (const auto index : topoOrder) {
        const auto& track = tracks[index];
        auto& bus = plan.tracks[index];
        if (!track.processingEnabled || !bus.active) {
            for (const auto id : track.devices) {
                const auto& device = devices[id];
                auto& stage = plan.stages[id];
                stage.firstLane = nextLane;
                nextLane += device.laneOutput.size();
            }
            continue;
        }
        auto phase = bus.input;
        bool dry = false;
        for (const auto id : track.devices) {
            const auto& device = devices[id];
            auto& stage = plan.stages[id];
            stage.firstLane = nextLane;
            nextLane += device.laneOutput.size();
            const bool instrument = device.kind == RuntimeKind::synth ||
                device.kind == RuntimeKind::modular || device.kind == RuntimeKind::drums ||
                device.kind == RuntimeKind::sampler;
            stage.active = device.chainPosition < track.pdcProcessCount;
            stage.observeInput = device.pdcDryTapRequired;
            if (!stage.active && !stage.observeInput) {
                continue;
            }
            stage.input = phase;
            // Track detector sends fan out only to effects that actually
            // consume a sidechain. A limiter before a compressor must not
            // serialize its own latency behind the compressor's detector.
            stage.detector = stage.active && device.consumesDetector;
            if (stage.detector) {
                stage.input = std::max(stage.input, bus.detectorInput);
                if (device.sidechainEnabled) {
                    const std::size_t sourcePort = device.sidechainPreFader
                        ? tracks[device.sidechainTrack].preTapIndex
                        : tracks[device.sidechainTrack].tapIndex;
                    plan.ports[sourcePort].active = true;
                    stage.input = std::max(stage.input,
                        plan.ports[sourcePort].arrival);
                }
            }
            if (stage.active) {
                for (const auto param : device.sampleParameters) {
                    for (const auto edge : parameters[param].modulations)
                        stage.input = std::max(stage.input,
                            plan.stages[modulations[edge].sourceDevice].output);
                }
            }
            if (stage.active && stage.input > phase)
                stage.feed.prepare(budget, stage.input - phase);
            const auto* limiter = std::get_if<Limiter>(&device.state);
            stage.output = stage.input +
                (stage.active && limiter ? limiter->latency_frames() : 0);
            if (stage.output > kMaxGraphLatency) {
                error = "PDC path exceeds 8192 frames at " + device.id;
                return false;
            }
            plan.ports[device.dryTapIndex].arrival = stage.input;
            plan.ports[device.dryTapIndex].active = stage.active || stage.observeInput;
            if (stage.active) {
                plan.ports[device.tapIndex].arrival = stage.output;
                plan.ports[device.tapIndex].active = true;
            }
            if (!instrument && !dry) {
                plan.ports[track.dryTapIndex].arrival = stage.input;
                plan.ports[track.dryTapIndex].active =
                    track.pdcDryTapRequired || track.pdcComplete;
                dry = true;
            }
            phase = stage.output;
            if (!stage.active) continue;
            if (!instrument) continue;
            budget.charge(1, sizeof(PdcMidi));
            budget.charge(kMaxLivePerformanceVoices, sizeof(LivePerformanceVoice));
            stage.midi = std::make_unique<PdcMidi>();
            stage.midi->target.devices.push_back(id);
            stage.midi->voices.reserve(kMaxLivePerformanceVoices);
            midiDelay = std::max(midiDelay, stage.input);
            for (std::size_t lane = 1; lane < device.laneOutput.size(); ++lane) {
                const auto port = stage.firstLane + lane;
                plan.ports[port].arrival = phase;
                if (lane < device.laneOutputEnabled.size() &&
                    device.laneOutputEnabled[lane])
                    connect(device.laneTargetTracks[lane], port, 1.0, false);
            }
        }
        if (!dry && !track.stats.frozen) {
            plan.ports[track.dryTapIndex].arrival = phase;
            plan.ports[track.dryTapIndex].active =
                track.pdcDryTapRequired || track.pdcComplete;
        }
        if (bus.complete) {
            plan.ports[track.preTapIndex].arrival = phase;
            plan.ports[track.tapIndex].arrival = phase;
            plan.ports[track.preTapIndex].active = true;
            plan.ports[track.tapIndex].active = true;
        }
        // Append in original summation order (independent lanes, sends, main).
        for (const auto& route : track.sends) {
            if (route.detectorEnabled &&
                plan.tracks[route.target].active &&
                tracks[route.target].pdcDetectorNeeded)
                connect(route.target, route.preFader ? track.preTapIndex : track.tapIndex,
                        route.gain, true);
            else if (route.audioEnabled)
                connect(route.target, route.preFader ? track.preTapIndex : track.tapIndex,
                        route.gain, false);
        }
        if (track.audioOutputEnabled)
            connect(track.outputTrack, track.tapIndex, 1.0, false);
    }
    for (std::size_t track = 0; track < tracks.size(); ++track) {
        for (const auto id : tracks[track].devices) {
            if (id < plan.stages.size() && plan.stages[id].midi) {
                plan.tracks[track].hasPerformanceConsumer = true;
                break;
            }
        }
    }
    for (const std::size_t port : pdcObservationPorts)
        if (port < plan.ports.size() && plan.ports[port].active)
            plan.latency = std::max(plan.latency, plan.ports[port].arrival);
    if (masterTapIndex < plan.ports.size())
        plan.latency = std::max(plan.latency, plan.ports[masterTapIndex].arrival);
    for (const auto& port : plan.ports) {
        if (port.active && port.arrival > plan.latency) {
            error = "PDC output root is earlier than one of its required inputs";
            return false;
        }
    }
    std::size_t activeEvents = 0;
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (events[i].track >= plan.tracks.size()) {
            error = "PDC scheduled event references an unknown track";
            return false;
        }
        if (plan.tracks[events[i].track].hasPerformanceConsumer) ++activeEvents;
    }
    budget.charge(activeEvents, 2 * sizeof(std::size_t));
    for (std::size_t i = 0; i < events.size(); ++i)
        if (plan.tracks[events[i].track].hasPerformanceConsumer)
            plan.tracks[events[i].track].events.push_back(i);
    plan.tags.prepare(budget, plan.latency);
    for (auto& port : plan.ports)
        if (port.active)
            port.history.prepare(budget, plan.latency - port.arrival);
    for (std::size_t i = 0; i < devices.size(); ++i) {
        const auto& device = devices[i];
        const auto& stage = plan.stages[i];
        if (!stage.active) continue;
        for (const auto param : device.parameters)
            plan.values[param].history.prepare(budget, plan.latency - stage.input);
        for (std::size_t j = 0; j < device.globalSourceIds.size(); ++j)
            plan.sources[device.publishedSourceOffset + j].prepare(budget, plan.latency - stage.output);
    }
    for (std::size_t i = 0; i < probes.size(); ++i) {
        const auto& probe = *probes[i];
        if (probe.sourceKind != ProbeSourceKind::tap &&
            plan.stages[probe.deviceIndex].active &&
            plan.stages[probe.deviceIndex].output < plan.latency)
            plan.probes[i].prepare(budget, plan.latency - plan.stages[probe.deviceIndex].output);
    }
    // Bound memory independently of the host's block size. The ring holds up
    // to 128 full-capacity event batches (or the complete delayed-window
    // worst case when smaller); denser input is rejected before render.
    const bool hasPerformanceConsumers = std::any_of(
        plan.tracks.begin(), plan.tracks.end(),
        [](const PdcTrack& track) { return track.hasPerformanceConsumer; });
    const auto worstCase = hasPerformanceConsumers
        ? (static_cast<std::size_t>(midiDelay) + 1) * config.performanceEventCapacity : 0;
    const auto bounded = kMaxPerformanceHistoryBatches * config.performanceEventCapacity;
    const auto count = std::min(worstCase, bounded);
    budget.charge(count, sizeof(PdcPerformance));
    plan.performance.resize(count);
    plan.fresh = true;
    plan.pureMonitor = options.monitorOnly;
    return true;
}

void Engine::Impl::resetPdc() noexcept {
    auto& plan = *pdc;
    // Invalid prefix is gated by tick, so no history needs a linear clear.
    plan.tick = plan.inputFrame = plan.performanceWrite = 0;
    plan.wrap = plan.tail = plan.release = false;
    plan.liveHistory = false;
    for (auto& track : plan.tracks) track.performanceTail = 0;
    for (const auto i : plan.pendingValues) plan.values[i].pending = false;
    plan.pendingValues.clear();
    plan.fresh = true;
    plan.pureMonitor = options.monitorOnly;
    for (auto& stage : plan.stages) {
        if (!stage.midi) continue;
        auto& midi = *stage.midi;
        midi.target.arrangementControls = {};
        midi.target.performanceControls = {};
        midi.target.performanceSustain.fill(false);
        midi.target.performanceSustainBySource = {};
        midi.voices.clear();
        midi.cursor = 0;
        midi.head = kNoPerformance;
    }
}

Stereo Engine::Impl::mixInputs(const std::vector<PdcInput>& inputs, std::uint32_t arrival) const noexcept {
    Stereo sum{};
    for (const auto& edge : inputs) {
        const auto& port = pdc->ports[edge.port];
        const auto sample = port.history.read(pdc->tick, arrival - port.arrival);
        sum.l += static_cast<float>(sample.l * edge.gain);
        sum.r += static_cast<float>(sample.r * edge.gain);
    }
    return sum;
}

Stereo Engine::Impl::alignedDetector(std::size_t id) const noexcept {
    if (!pdc->stages[id].detector) return {};
    const auto& device = devices[id];
    const auto phase = pdc->stages[id].input;
    auto detector = mixInputs(pdc->tracks[device.track].detectors, phase);
    if (device.sidechainEnabled) {
        const auto& track = tracks[device.sidechainTrack];
        const auto& port = pdc->ports[device.sidechainPreFader ? track.preTapIndex : track.tapIndex];
        const auto sample = port.history.read(pdc->tick, phase - port.arrival);
        detector.l += sample.l;
        detector.r += sample.r;
    }
    return detector;
}

void Engine::Impl::beginTick(std::uint32_t offset, bool monitor) noexcept {
    auto& plan = *pdc;
    PdcTag tag;
    tag.frame = plan.inputFrame;
    if (exclusiveEnd && tag.frame >= *exclusiveEnd && !plan.tail) {
        plan.tail = true;
        plan.release = true;
    }
    tag.release = std::exchange(plan.release, false);
    tag.arrangement = !monitor && !plan.tail;
    tag.wrap = std::exchange(plan.wrap, false) && tag.arrangement;
    tag.restart = tag.wrap && loop.mode == LoopMode::restartFromPreRoll;
    const auto tempo = clock->at_frame(tag.frame);
    if (monitor) {
        if (!monitorClockActive) monitorQuarterPosition = tempo.qn;
        monitorClockActive = true;
        tag.quarter = monitorQuarterPosition;
        tag.bpm = clock->bpm_at_qn(tag.quarter);
        monitorQuarterPosition += static_cast<long double>(tag.bpm) /
                                  (60.0L * static_cast<long double>(config.sampleRate));
    } else {
        monitorClockActive = false;
        tag.quarter = tempo.qn;
        tag.bpm = tempo.bpm;
    }
    if (tag.arrangement) {
        auto fence = exclusiveEnd;
        if (loopActive && loop.mode == LoopMode::restartFromPreRoll) fence = loop.endFrame;
        if (fence && *fence > tag.frame)
            tag.window = static_cast<std::uint32_t>(std::min<std::uint64_t>(*fence - tag.frame, tag.window));
        ++plan.inputFrame;
        if (loopActive && plan.inputFrame >= loop.endFrame) {
            plan.inputFrame = loop.startFrame;
            plan.wrap = true;
        }
    }
    tag.nextFrame = plan.inputFrame;
    while (performanceEventCursor < performanceEventCount &&
           performanceEvents[performanceEventCursor].event.frameOffset <= offset) {
        const auto& event = performanceEvents[performanceEventCursor++].event;
        if (event.track.value >= tracks.size() || event.track.value >= plan.tracks.size()) continue;
        const auto& trackDevices = tracks[event.track.value].devices;
        if (!plan.tracks[event.track.value].hasPerformanceConsumer) continue;
        const auto serial = plan.performanceWrite++;
        plan.performance[serial % plan.performance.size()] = {event};
        // Append once to this track's ordered list. Each instrument owns a
        // read cursor. Never follow a stale tail after all readers caught up.
        bool pending = false;
        for (const auto id : trackDevices) {
            if (id < plan.stages.size()) {
                auto* midi = plan.stages[id].midi.get();
                if (!midi) continue;
                if (midi->head == kNoPerformance) midi->head = serial;
                else pending = true;
            }
        }
        auto& tail = plan.tracks[event.track.value].performanceTail;
        if (pending) plan.performance[tail % plan.performance.size()].next = serial;
        tail = serial;
        plan.liveHistory = true;
    }
    tag.performanceEnd = plan.performanceWrite;
    plan.tags.write(plan.tick, tag);
}

void Engine::Impl::stageMidi(std::size_t id, const PdcTag& tag) noexcept {
    auto& device = devices[id];
    auto& midi = *pdc->stages[id].midi;
    const auto& indices = pdc->tracks[device.track].events;
    if (tag.wrap) {
        midi.cursor = static_cast<std::size_t>(std::lower_bound(indices.begin(), indices.end(), tag.frame,
            [&](std::size_t i, std::uint64_t frame) { return events[i].frame < frame; }) - indices.begin());
    }
    const auto scheduled = [&] {
        return tag.arrangement && midi.cursor < indices.size() &&
               events[indices[midi.cursor]].frame <= tag.frame;
    };
    if (!tag.wrap && !tag.release && !scheduled() && midi.head >= tag.performanceEnd) return;
    midiTarget = &midi.target;
    livePerformanceVoices.swap(midi.voices);
    if (tag.release || (tag.wrap && !tag.restart)) {
        if (auto* synth = std::get_if<Synthesizer>(&device.state)) {
            synth->latch_tail_controls();
            synth->allNotesOff(false);
        } else if (auto* rack = std::get_if<DrumRack>(&device.state)) {
            rack->latch_tail_controls();
            rack->allNotesOff(false);
        } else if (auto* state = std::get_if<ModularState>(&device.state)) {
            if (state->renderer) state->renderer->all_notes_off();
        }
    }
    if (tag.release) {
        livePerformanceVoices.clear();
        midi.target.performanceSustain.fill(false);
        midi.target.performanceSustainBySource = {};
        resetChannelControlBank(device.track, false);
        resetChannelControlBank(device.track, true);
    } else if (tag.wrap) {
        if (tag.restart) {
            restoreChannelControlBank(device.track, true, midi.target.performanceControls);
        } else {
            for (const auto changed : loopArrangementChangedChannels) {
                if (changed.track == device.track)
                    restoreLoopArrangementControlChannel(device.track, changed.channel,
                                                         loopArrangementControls[device.track]);
            }
        }
        replayLivePerformanceVoices();
    }
    while (scheduled()) dispatchEvent(events[indices[midi.cursor++]]);
    while (midi.head < tag.performanceEnd) {
        const auto& slot = pdc->performance[midi.head % pdc->performance.size()];
        handlePerformanceEvent(slot.event);
        midi.head = slot.next;
    }
    compactPerformanceVoices();
    livePerformanceVoices.swap(midi.voices);
    midiTarget = nullptr;
}

void Engine::Impl::stageBoundary(std::size_t id, const PdcTag& tag) noexcept {
    auto& device = devices[id];
    const auto& stage = pdc->stages[id];
    if (preparingCheckpoint && tag.frame == loop.startFrame && tag.arrangement) {
        if (stage.input == stage.output) {
            std::visit([&](const auto& node) {
                using T = std::decay_t<decltype(node)>;
                if constexpr (!std::is_same_v<T, std::monostate>)
                    copyNodeStateIfPresent<T>(pdc->checkpoint->saved[id], device.state);
            }, device.state);
        }
        for (const auto param : device.parameters)
            pdc->checkpoint->savedParameters[param] = parameters[param].lastApplied;
    }
    if (tag.restart && pdc->checkpoint) {
        // Never copy a native delay line at wrap. Its unread frames belong to
        // the previous pass. Only the envelope rewinds, on the OUTPUT tag.
        if (stage.input == stage.output) copyDeviceState(id, pdc->checkpoint->saved[id]);
        for (const auto param : device.parameters) {
            auto& value = parameters[param];
            value.lastApplied = stage.input == stage.output ? pdc->checkpoint->savedParameters[param]
                : std::numeric_limits<double>::quiet_NaN();
            if (!value.sampleDriven) (void)applyParameter(param, value.smoothedValue);
        }
    }
    if (stage.midi) stageMidi(id, tag);
}

Stereo Engine::Impl::alignedLimiter(std::size_t id, Stereo input) noexcept {
    auto& node = std::get<Limiter>(devices[id].state);
    const auto output = pdc->stages[id].output;
    if (pdc->tick < output) return node.process(input);
    const auto& tag = pdc->tags.read(pdc->tick, output);
    if (preparingCheckpoint && tag.frame == loop.startFrame && tag.arrangement)
        std::get<Limiter>(pdc->checkpoint->saved[id]).restore_gain_envelope(node.gain_envelope());
    if (tag.restart && pdc->checkpoint)
        node.restore_gain_envelope(std::get<Limiter>(pdc->checkpoint->saved[id]).gain_envelope());
    return node.process_window(input, tag.window);
}

void Engine::Impl::finishTick(Stereo& sample, std::uint32_t offset) noexcept {
    auto& plan = *pdc;
    const bool valid = plan.tick >= plan.latency;
    for (std::size_t i = 0; i < taps.size(); ++i) {
        auto& audio = taps[i].samples[offset];
        auto& port = plan.ports[i];
        if (!port.active) {
            audio = {};
            continue;
        }
        const auto value = port.history.align(plan.tick, audio);
        audio = valid ? value : Stereo{};
    }
    sample = taps[masterTapIndex].samples[offset];
    // Static controls do not incur per-tick reads. A newly changed value
    // keeps its lane active until the last change reaches the public reader.
    for (std::size_t pos = 0; pos < plan.pendingValues.size();) {
        const auto i = plan.pendingValues[pos];
        auto& lane = plan.values[i];
        if (lane.history.data.empty()) {
            lane.pending = false;
            plan.pendingValues[pos] = plan.pendingValues.back();
            plan.pendingValues.pop_back();
            continue;
        }
        const auto& param = parameters[i];
        const auto value = lane.history.align(plan.tick,
            {static_cast<float>(param.baseNow), static_cast<float>(param.targetNow)});
        if (valid && plan.tick >= lane.first) {
            publishedBases[i].store(value.base, std::memory_order_relaxed);
            publishedTargets[i].store(value.target, std::memory_order_relaxed);
        }
        if (plan.tick >= lane.last) {
            lane.pending = false;
            plan.pendingValues[pos] = plan.pendingValues.back();
            plan.pendingValues.pop_back();
        } else {
            ++pos;
        }
    }
    if (probeCaptureBlock) captureProbeSamples(offset);
    if (valid) timelineFrame = plan.tags.read(plan.tick, plan.latency).nextFrame;
    ++plan.tick;
}

void Engine::Impl::processPdcRange(float* left, float* right, std::uint32_t frames,
                                  bool advance, bool monitor) noexcept {
    if (advance) pdc->fresh = false;
    lastTapFrames = 0;
    beginProbeBlock(frames, advance);
    for (std::uint32_t i = 0; i < frames; ++i) {
        if (advance) {
            drainControlQueue();
            applyPendingControls();
        }
        beginTick(i, monitor);
        Stereo sample{};
        processSample<true>(sample, i, monitor);
        finishTick(sample, i);
        left[i] = sample.l;
        right[i] = sample.r;
        ++lastTapFrames;
        if (advance) {
            ++monotonicFrame;
            publishedTimeline.store(timelineFrame, std::memory_order_release);
            publishedMonotonic.store(monotonicFrame, std::memory_order_release);
        }
    }
}
