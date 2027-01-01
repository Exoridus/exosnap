#pragma once
#include "EditCommandTypes.h"
#include "EditRenderSnapshot.h"
#include <exosnap/engine/audio_media_manifest.h>
#include <exosnap/engine/edit_timeline.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace exosnap::edit {

namespace detail {
template <typename T, typename Key>
std::vector<T> EntityDifference(const std::vector<T>& left, const std::vector<T>& right, Key key) {
    // Validated entities have unique stable keys. Full value equality still
    // determines the delta, including changes that preserve the identity.
    std::unordered_map<Id, const T*> indexed;
    indexed.reserve(right.size());
    for (const auto& value : right)
        indexed.emplace(key(value), &value);
    std::vector<T> result;
    for (const auto& value : left) {
        const auto found = indexed.find(key(value));
        if (found == indexed.end() || !(value == *found->second))
            result.push_back(value);
    }
    return result;
}
} // namespace detail

// Values use microseconds. Assets reference immutable source descriptors; history stores metadata deltas.
class Workspace {
    friend EditPreview PreviewEdit(const EditSnapshot&, const EditCommand&);

  public:
    Workspace() : tracks_{{nextId(), TrackType::Video}, {nextId(), TrackType::Audio}} {
    }

    [[nodiscard]] Revision revision() const {
        return revision_;
    }
    [[nodiscard]] size_t historyBytes() const {
        return history_bytes_;
    }
    [[nodiscard]] std::set<std::pair<Id, uint64_t>> retainedSourceVersions() const {
        std::set<std::pair<Id, uint64_t>> versions;
        for (const auto& source : assets_)
            versions.emplace(source.id, source.source_version);
        for (const auto& command : history_) {
            for (const auto& source : command.sources_before)
                versions.emplace(source->id, source->source_version);
            for (const auto& source : command.sources_after)
                versions.emplace(source->id, source->source_version);
        }
        return versions;
    }
    [[nodiscard]] bool trackLocked(Id id) const {
        return locked_tracks_.contains(id);
    }
    bool setTrackLocked(Id id, bool locked) {
        if (!mutableTrack(id))
            return false;
        if (locked)
            locked_tracks_.insert(id);
        else
            locked_tracks_.erase(id);
        snapshot_cache_.reset();
        return true;
    }
    [[nodiscard]] std::shared_ptr<const EditSnapshot> snapshot() const {
        if (snapshot_cache_ && snapshot_cache_->revision == revision_)
            return snapshot_cache_;
        auto value = std::make_shared<EditSnapshot>();
        value->revision = revision_;
        value->tracks = tracks_;
        value->clips = clips_;
        value->junctions = transitions_;
        value->result_range = result_range_;
        value->output_fps = output_fps_;
        value->output_width = output_width_;
        value->output_height = output_height_;
        value->id_high_watermark = next_id_;
        value->spacers = spacers_;
        value->locked_track_ids.assign(locked_tracks_.begin(), locked_tracks_.end());
        value->timeline_end = timeline_end_;
        value->source_version_high_watermark = source_version_high_watermark_;
        for (const auto& source : assets_) {
            auto asset = std::make_shared<Asset>(source);
            asset->monitor_selection.reset();
            value->assets.push_back(std::move(asset));
        }
        snapshot_cache_ = value;
        return value;
    }
    // Rebuild into a detached candidate. Invalid documents cannot partially replace
    // the live timeline, and undo commands from another project never cross over.
    bool restoreProject(const EditSnapshot& saved) {
        constexpr Time max_time = 10LL * 366 * 24 * 60 * 60 * 1'000'000;
        constexpr auto max_fps_component = static_cast<uint32_t>((std::numeric_limits<int>::max)());
        const auto time = [](Time value) { return value >= 0 && value <= max_time; };
        if (saved.assets.size() > 2048 || saved.tracks.size() > 256 || saved.clips.size() > 4096 ||
            saved.junctions.size() > 4096 || saved.spacers.size() > 2048 ||
            saved.id_high_watermark == (std::numeric_limits<Id>::max)() ||
            saved.source_version_high_watermark == (std::numeric_limits<uint64_t>::max)() || !saved.output_fps.den ||
            saved.output_fps.den > max_fps_component || saved.output_fps.num > max_fps_component ||
            static_cast<uint64_t>(saved.output_fps.num) > 1000ULL * saved.output_fps.den || saved.output_width < 0 ||
            saved.output_width > 32768 || saved.output_height < 0 || saved.output_height > 32768 ||
            !time(saved.timeline_end.end_us) || !time(saved.result_range.in_us) || !time(saved.result_range.out_us))
            return false;
        std::set<Id> ids;
        const auto unique = [&](Id id) { return id && id <= saved.id_high_watermark && ids.insert(id).second; };
        Workspace candidate;
        for (const auto& asset : saved.assets) {
            if (!asset || !unique(asset->id) || asset->path.empty() || !time(asset->duration) ||
                asset->source_version > saved.source_version_high_watermark ||
                asset->markers.size() > kMaxRecordingMarkers || asset->width < 0 || asset->width > 32768 ||
                asset->height < 0 || asset->height > 32768 || !std::isfinite(asset->fps) || asset->fps < 0 ||
                asset->fps > 1000 || asset->fps_num < 0 || asset->fps_den <= 0)
                return false;
            for (const auto& marker : asset->markers)
                if (marker.time_ms > static_cast<uint64_t>(max_time / 1000))
                    return false;
            if (asset->source_descriptor) {
                std::set<uint32_t> indices;
                std::set<engine::AudioTrackId> identities;
                std::set<engine::AudioTrackId> audio;
                for (const auto& stream : asset->source_descriptor->streams) {
                    if (!time(stream.source_span.in_us) || !time(stream.source_span.out_us) ||
                        stream.source_span.out_us <= stream.source_span.in_us ||
                        stream.source_span.out_us > asset->duration || !time(stream.timeline_offset_us) ||
                        stream.ref.stream_identity == engine::AudioTrackId{} ||
                        !indices.insert(stream.ref.container_index).second ||
                        !identities.insert(stream.ref.stream_identity).second)
                        return false;
                    if (stream.ref.kind == engine::TimelineStreamKind::Audio) {
                        if (stream.codec.channels == 0 || stream.codec.channels > 2)
                            return false;
                        audio.insert(stream.ref.stream_identity);
                    }
                }
                if (const auto& mix = asset->input_mix_selection) {
                    if (mix->asset_identity_fingerprint != asset->source_descriptor->asset_identity_fingerprint)
                        return false;
                    for (const auto& id : mix->selected_stream_identities)
                        if (!audio.erase(id))
                            return false;
                }
            } else if (asset->input_mix_selection || asset->mix_decision_required) {
                return false;
            }
            candidate.assets_.push_back(*asset);
        }
        for (const auto& track : saved.tracks)
            if (!unique(track.id))
                return false;
        for (const auto& clip : saved.clips)
            if (!unique(clip.id) || clip.group > saved.id_high_watermark || !time(clip.start) ||
                !time(clip.source_in) || !time(clip.source_out) || clip.source_out <= clip.source_in ||
                !time(clip.fade_in.duration_us) || !time(clip.fade_out.duration_us) ||
                !engine::EvaluateCurve(clip.fade_in.curve, 0) || !engine::EvaluateCurve(clip.fade_out.curve, 0) ||
                clip.gain_envelope.ranges.size() > 1024)
                return false;
        for (const auto& spacer : saved.spacers)
            if (!unique(spacer.id) || !time(spacer.start_us) || !time(spacer.duration_us))
                return false;
        for (const auto& junction : saved.junctions)
            if (!unique(junction.id) || !time(junction.duration) || !time(junction.in_us) || !time(junction.out_us) ||
                !time(junction.cut_us) || !time(junction.incoming_anchor_us) ||
                !engine::EvaluateCurve(junction.curve, 0))
                return false;
        if (std::any_of(saved.clips.begin(), saved.clips.end(),
                        [&](const auto& clip) { return clip.group && ids.contains(clip.group); }))
            return false;
        candidate.tracks_ = saved.tracks;
        for (const auto id : saved.locked_track_ids)
            if (!candidate.mutableTrack(id) || !candidate.locked_tracks_.insert(id).second)
                return false;
        candidate.next_id_ = saved.id_high_watermark;
        candidate.clips_ = saved.clips;
        candidate.transitions_ = saved.junctions;
        candidate.result_range_ = saved.result_range;
        candidate.spacers_ = saved.spacers;
        candidate.timeline_end_ = saved.timeline_end;
        candidate.output_fps_ = saved.output_fps;
        candidate.output_width_ = saved.output_width;
        candidate.output_height_ = saved.output_height;
        candidate.source_version_high_watermark_ = saved.source_version_high_watermark;
        candidate.revision_ = revision_ + 1;
        if (!candidate.validate() || candidate.clips_ != saved.clips || candidate.transitions_ != saved.junctions ||
            candidate.result_range_ != saved.result_range || candidate.timeline_end_ != saved.timeline_end)
            return false;
        *this = std::move(candidate);
        return true;
    }
    CommandResult apply(const EditCommand& command, Revision expected_revision) {
        if (expected_revision != revision_)
            return rejected(EditErrorCode::StaleRevision);
        auto candidate = workingCopy();
        candidate.last_error_.reset();
        std::visit([&candidate](const auto& value) { candidate.execute(value); }, command);
        candidate.validate();
        if (candidate.last_error_)
            return {CommandStatus::Rejected, revision_, candidate.last_error_, {}, {}};
        if (candidate.source_binding_changes_.empty() && candidate.clips_ == clips_ && candidate.tracks_ == tracks_ &&
            candidate.transitions_ == transitions_ && candidate.result_range_ == result_range_ &&
            candidate.spacers_ == spacers_ && candidate.timeline_end_ == timeline_end_ &&
            candidate.output_fps_ == output_fps_ && candidate.output_width_ == output_width_ &&
            candidate.output_height_ == output_height_)
            return {CommandStatus::NoOp, revision_, {}, {}, {}};
        const auto old_ids = clips_;
        const auto old_tracks = tracks_;
        if (!publish(candidate))
            return {CommandStatus::Rejected,
                    revision_,
                    last_error_.value_or(EditError{EditErrorCode::InvalidTarget, {}, {}}),
                    {},
                    {}};
        CommandResult result{CommandStatus::Applied, revision_, {}, {}, "edit.command"};
        result.changed_ids = candidate.source_binding_changes_;
        std::unordered_set<Id> current_ids;
        current_ids.reserve(clips_.size());
        for (const auto& clip : clips_)
            current_ids.insert(clip.id);
        for (const auto& clip : difference(clips_, old_ids))
            result.changed_ids.push_back(clip.id);
        for (const auto& clip : old_ids)
            if (!current_ids.contains(clip.id))
                result.changed_ids.push_back(clip.id);
        for (const auto& track : tracks_)
            if (std::find(old_tracks.begin(), old_tracks.end(), track) == old_tracks.end())
                result.changed_ids.push_back(track.id);
        for (const auto& spacer : spacers_)
            result.changed_ids.push_back(spacer.id);
        return result;
    }
    CommandResult undoCommand() {
        if (!undo())
            return {CommandStatus::NoOp, revision_, {}, {}, {}};
        return {CommandStatus::Applied, revision_, {}, {}, "edit.undo"};
    }
    CommandResult redoCommand() {
        if (!redo())
            return {CommandStatus::NoOp, revision_, {}, {}, {}};
        return {CommandStatus::Applied, revision_, {}, {}, "edit.redo"};
    }
    [[nodiscard]] const std::vector<Asset>& assets() const {
        return assets_;
    }
    [[nodiscard]] uint64_t monitoringRevision() const {
        return monitoring_revision_;
    }
    // Establishes the first observed digest of a provisional source. A known
    // expected digest is immutable and a mismatch leaves every reference intact.
    bool establishAssetIdentity(Id id, const std::array<uint8_t, 32>& observed) {
        const auto found =
            std::find_if(assets_.begin(), assets_.end(), [id](const auto& asset) { return asset.id == id; });
        if (found == assets_.end() || !found->source_descriptor)
            return false;
        const auto expected = found->source_descriptor->asset_identity_fingerprint;
        const bool known = std::any_of(expected.begin(), expected.end(), [](auto byte) { return byte != 0; });
        if (known)
            return expected == observed;
        auto descriptor = std::make_shared<ValidatedSourceDescriptor>(*found->source_descriptor);
        descriptor->asset_identity_fingerprint = observed;
        found->source_descriptor = std::move(descriptor);
        if (found->input_mix_selection)
            found->input_mix_selection->asset_identity_fingerprint = observed;
        for (auto& command : history_) {
            const auto rebind = [&](auto& mixes) {
                for (auto& mix : mixes)
                    if (mix.asset == id && mix.source_version == found->source_version && mix.selection &&
                        std::none_of(mix.selection->asset_identity_fingerprint.begin(),
                                     mix.selection->asset_identity_fingerprint.end(),
                                     [](auto byte) { return byte != 0; }))
                        mix.selection->asset_identity_fingerprint = observed;
            };
            rebind(command.mixes_before);
            rebind(command.mixes_after);
            const auto bind_source = [&](auto& sources) {
                for (auto& source : sources) {
                    if (source->id != id || source->source_version != found->source_version ||
                        !source->source_descriptor)
                        continue;
                    const auto& fingerprint = source->source_descriptor->asset_identity_fingerprint;
                    if (std::any_of(fingerprint.begin(), fingerprint.end(), [](auto byte) { return byte != 0; }))
                        continue;
                    auto rebound = std::make_shared<Asset>(*source);
                    auto rebound_descriptor = std::make_shared<ValidatedSourceDescriptor>(*source->source_descriptor);
                    rebound_descriptor->asset_identity_fingerprint = observed;
                    rebound->source_descriptor = std::move(rebound_descriptor);
                    if (rebound->input_mix_selection)
                        rebound->input_mix_selection->asset_identity_fingerprint = observed;
                    source = std::move(rebound);
                }
            };
            bind_source(command.sources_before);
            bind_source(command.sources_after);
        }
        snapshot_cache_.reset();
        return true;
    }

    // Finalizes trusted import facts without creating an authored undo step.
    // Resolved user choices and records for other source versions stay intact.
    bool establishRecordedDefault(Id id, uint64_t version, const InputMixSelection& mix,
                                  std::shared_ptr<const ValidatedSourceDescriptor> verified_descriptor) {
        const auto found =
            std::find_if(assets_.begin(), assets_.end(), [id](const auto& source) { return source.id == id; });
        if (found == assets_.end() || found->source_version != version || !found->source_descriptor ||
            mix.authority != InputMixAuthority::VerifiedRecordedDefault ||
            found->source_descriptor->asset_identity_fingerprint != mix.asset_identity_fingerprint ||
            std::none_of(mix.asset_identity_fingerprint.begin(), mix.asset_identity_fingerprint.end(),
                         [](auto byte) { return byte != 0; }))
            return false;
        std::set<engine::AudioTrackId> selected;
        for (const auto identity : mix.selected_stream_identities)
            if (!selected.insert(identity).second ||
                std::none_of(found->source_descriptor->streams.begin(), found->source_descriptor->streams.end(),
                             [&](const auto& stream) {
                                 return stream.ref.kind == engine::TimelineStreamKind::Audio &&
                                        stream.ref.stream_identity == identity;
                             }))
                return false;
        if (!verified_descriptor || !verified_descriptor->audio_identities_verified ||
            verified_descriptor->file_identity != found->source_descriptor->file_identity ||
            verified_descriptor->asset_identity_fingerprint != mix.asset_identity_fingerprint ||
            verified_descriptor->streams.size() != found->source_descriptor->streams.size())
            return false;
        for (size_t index = 0; index < verified_descriptor->streams.size(); ++index)
            if (verified_descriptor->streams[index].ref != found->source_descriptor->streams[index].ref)
                return false;
        const bool metadata_changed = !found->source_descriptor->audio_identities_verified;
        if (metadata_changed)
            found->source_descriptor = verified_descriptor;
        const auto promote = [&](Asset& source) {
            if (source.id != id || source.source_version != version || !source.mix_decision_required)
                return false;
            source.input_mix_selection = mix;
            source.mix_decision_required = false;
            return true;
        };
        const bool current_changed = promote(*found);
        if (current_changed) {
            RebaseImportedAudioDefaults(clips_, id, mix);
            ++monitoring_revision_;
        }
        bool changed = current_changed || metadata_changed;
        const auto key = std::pair{id, version};
        for (auto& command : history_) {
            const auto rebase_pending = [&](auto& pending, auto& clips) {
                if (std::find(pending.begin(), pending.end(), key) == pending.end())
                    return;
                RebaseImportedAudioDefaults(clips, id, mix);
                std::erase(pending, key);
                changed = true;
            };
            rebase_pending(command.pending_sources_before, command.before);
            rebase_pending(command.pending_sources_after, command.after);
            const auto promote_mixes = [&](auto& states) {
                for (auto& state : states)
                    if (state.asset == id && state.source_version == version && state.decision_required) {
                        state.selection = mix;
                        state.decision_required = false;
                        changed = true;
                    }
            };
            promote_mixes(command.mixes_before);
            promote_mixes(command.mixes_after);
            const auto promote_sources = [&](auto& sources) {
                for (auto& source : sources)
                    if (source->id == id && source->source_version == version && source->source_descriptor &&
                        (source->mix_decision_required || !source->source_descriptor->audio_identities_verified)) {
                        auto finalized = std::make_shared<Asset>(*source);
                        finalized->source_descriptor = verified_descriptor;
                        promote(*finalized);
                        source = std::move(finalized);
                        changed = true;
                    }
            };
            promote_sources(command.sources_before);
            promote_sources(command.sources_after);
        }
        if (!changed)
            return false;
        history_bytes_ = 0;
        for (auto& command : history_) {
            command.bytes = commandBytes(command);
            history_bytes_ += command.bytes;
        }
        while (history_bytes_ > kHistoryBudget && cursor_ > 0) {
            history_bytes_ -= history_.front().bytes;
            history_.erase(history_.begin());
            --cursor_;
        }
        while (history_bytes_ > kHistoryBudget && !history_.empty()) {
            history_bytes_ -= history_.back().bytes;
            history_.pop_back();
        }
        snapshot_cache_.reset();
        return true;
    }
    [[nodiscard]] bool canCrossfade(Id outgoing, Id incoming, Time requested = 500'000) const {
        auto candidate = workingCopy();
        return candidate.crossfade(outgoing, incoming, requested);
    }
    bool setMonitorSelection(Id id, engine::MonitorSelectionSnapshot selection) {
        const auto found =
            std::find_if(assets_.begin(), assets_.end(), [id](const auto& asset) { return asset.id == id; });
        if (found == assets_.end())
            return false;
        found->monitor_selection = std::move(selection);
        ++monitoring_revision_;
        return true;
    }
    // Confirms an unresolved source mix and its default audio enablement as one
    // undoable change. Explicit clip enablement is preserved. Empty confirms
    // silence. Replacing a resolved choice requires explicit transient audition mode.
    bool resolveInputMix(Id asset_id, const std::vector<engine::AudioTrackId>& selected,
                         bool replace_existing = false) {
        const auto found = std::find_if(assets_.begin(), assets_.end(),
                                        [asset_id](const auto& asset) { return asset.id == asset_id; });
        if (found == assets_.end() || !found->source_descriptor ||
            (!found->mix_decision_required && !replace_existing) || revision_ == (std::numeric_limits<Revision>::max)())
            return false;
        std::set<engine::AudioTrackId> chosen;
        for (const auto identity : selected) {
            const auto& streams = found->source_descriptor->streams;
            if (std::none_of(streams.begin(), streams.end(),
                             [&](const auto& stream) {
                                 return stream.ref.kind == engine::TimelineStreamKind::Audio &&
                                        stream.ref.stream_identity == identity;
                             }) ||
                !chosen.insert(identity).second) {
                last_error_ = EditError{EditErrorCode::SourceChanged, {asset_id}, {}};
                return false;
            }
        }
        const auto rebase = [&](std::vector<Clip>& clips) {
            for (auto& clip : clips) {
                if (clip.asset != asset_id || !clip.stream || clip.stream->kind != engine::TimelineStreamKind::Audio)
                    continue;
                const bool audible = chosen.contains(clip.stream->stream_identity);
                if (clip.enabled == clip.original_enabled)
                    clip.enabled = audible;
                clip.original_enabled = audible;
            }
        };
        auto candidate = workingCopy();
        rebase(candidate.clips_);
        InputMixSelection mix;
        mix.asset_identity_fingerprint = found->source_descriptor->asset_identity_fingerprint;
        mix.selected_stream_identities = selected;
        mix.authority = InputMixAuthority::UserConfirmed;
        auto& source = candidate.assets_[static_cast<size_t>(found - assets_.begin())];
        source.input_mix_selection = std::move(mix);
        source.mix_decision_required = false;
        return publish(candidate, asset_id);
    }
    [[nodiscard]] const std::vector<Track>& tracks() const {
        return tracks_;
    }
    [[nodiscard]] const std::vector<Clip>& clips() const {
        return clips_;
    }
    [[nodiscard]] const std::vector<Transition>& transitions() const {
        return transitions_;
    }
    [[nodiscard]] engine::TimelineSnapshot timeline() const {
        return RenderTimeline(*snapshot());
    }
    bool crossfade(Id outgoing, Id incoming, Time requested = 500'000) {
        const auto* a = clip(outgoing);
        const auto* b = clip(incoming);
        if (!a || !b || a->track != b->track || requested <= 0 || a->start >= b->start)
            return false;
        const auto track =
            std::find_if(tracks_.begin(), tracks_.end(), [a](const auto& t) { return t.id == a->track; });
        if (track == tracks_.end() || track->type != TrackType::Video)
            return false;
        auto transitions = transitions_;
        auto existing = std::find_if(transitions.begin(), transitions.end(), [outgoing, incoming](const auto& t) {
            return t.outgoing == outgoing && t.incoming == incoming;
        });
        const Time old = existing == transitions.end() ? 0 : existing->duration;
        if (a->end() - b->start != old)
            return false;
        Time available_a = a->duration();
        Time available_b = b->duration();
        for (const auto& t : transitions) {
            if (t.incoming == outgoing)
                available_a -= t.duration;
            if (t.outgoing == incoming)
                available_b -= t.duration;
        }
        const Time duration = std::min({requested, available_a - 1, available_b - 1});
        if (duration <= 0)
            return false;
        if (existing == transitions.end())
            transitions.push_back({outgoing, incoming, TransitionKind::Crossfade, duration});
        else {
            existing->duration = duration;
            existing->kind = TransitionKind::Crossfade;
            existing->anchor = JunctionAnchor::FullOverlap;
        }
        auto after = clips_;
        // Ripple the suffix as one transaction so later cuts do not acquire gaps.
        for (auto& c : after)
            if (c.start >= b->start)
                if (!addTime(c.start, old - duration, c.start))
                    return false;
        return commit(std::move(after), outgoing, std::move(transitions));
    }
    bool removeCrossfade(Id outgoing) {
        const auto found = std::find_if(transitions_.begin(), transitions_.end(),
                                        [outgoing](const auto& junction) { return junction.outgoing == outgoing; });
        if (found == transitions_.end() || found->kind != TransitionKind::Crossfade)
            return false;
        const auto midpoint = found->in_us + (found->out_us - found->in_us) / 2;
        return apply(SetHardCut{found->id, midpoint}, revision_).status == CommandStatus::Applied;
    }
    [[nodiscard]] Id selection() const {
        return selection_;
    }
    void select(Id id) {
        selection_ = clip(id) ? id : 0;
    }
    [[nodiscard]] Time playhead() const {
        return playhead_;
    }
    void seek(Time value) {
        playhead_ = std::clamp<Time>(value, 0, duration());
    }
    [[nodiscard]] Time duration() const {
        Time end = timeline_end_.mode == TimelineEndMode::FixedEnd ? timeline_end_.end_us : 0;
        for (const auto& c : clips_)
            end = std::max(end, c.end());
        for (const auto& spacer : spacers_)
            end = std::max(end, spacer.end());
        return end;
    }
    [[nodiscard]] const Asset* asset(Id id) const {
        auto it = std::find_if(assets_.begin(), assets_.end(), [id](const auto& a) { return a.id == id; });
        return it == assets_.end() ? nullptr : &*it;
    }
    [[nodiscard]] const Clip* clip(Id id) const {
        auto it = std::find_if(clips_.begin(), clips_.end(), [id](const auto& c) { return c.id == id; });
        return it == clips_.end() ? nullptr : &*it;
    }
    [[nodiscard]] const Clip* active(Time at, TrackType type = TrackType::Video) const {
        for (auto track = tracks_.rbegin(); track != tracks_.rend(); ++track) {
            if (track->type != type)
                continue;
            for (const auto& c : clips_)
                if (c.track == track->id && c.start <= at && at < c.end())
                    return &c;
        }
        return nullptr;
    }
    Id addTrack(TrackType type) {
        const Id previous = next_id_;
        const auto result = apply(CreateTrack{type, tracks_.size(), {}}, revision_);
        return result.status == CommandStatus::Applied ? previous + 1 : 0;
    }
    Id addAsset(Asset asset) {
        for (auto& current : assets_)
            if (current.path == asset.path && current.state == asset.state &&
                ((!current.source_descriptor && !asset.source_descriptor) ||
                 (current.source_descriptor && asset.source_descriptor &&
                  current.source_descriptor->asset_identity_fingerprint ==
                      asset.source_descriptor->asset_identity_fingerprint)) &&
                (current.duration == asset.duration || current.duration <= 0)) {
                if (current.duration <= 0 && asset.duration > 0) {
                    asset.id = current.id;
                    current = std::move(asset);
                    ++revision_;
                    snapshot_cache_.reset();
                }
                return current.id;
            }
        asset.id = nextId();
        if (!asset.id)
            return 0;
        ++revision_;
        snapshot_cache_.reset();
        assets_.push_back(std::move(asset));
        return assets_.back().id;
    }
    bool insert(Id asset_id, Time start = -1) {
        return insertAssets({asset_id}, start);
    }
    bool insertAssets(const std::vector<Id>& ids, Time start = -1, bool auto_crossfade = true) {
        auto candidate = workingCopy();
        if (start < 0)
            start = duration();
        Id first = 0;
        for (const auto id : ids) {
            const auto* source = asset(id);
            if (!source)
                return false;
            candidate.execute(AddAssetGroup{id, start, 0, {}, source->input_mix_selection, true, auto_crossfade});
            if (candidate.last_error_)
                return false;
            if (!first)
                first = candidate.selection_;
            if (!addTime(start, source->duration, start))
                return false;
        }
        candidate.selection_ = first;
        return publish(candidate);
    }
    bool move(Id id, Time start) {
        const auto* selected = clip(id);
        if (!selected || start < 0)
            return false;
        return apply(Move{{id}, start - selected->start, {}, {}, true}, revision_).status == CommandStatus::Applied;
    }
    bool trim(Id id, Time source_in, Time source_out, bool auto_crossfade = true) {
        const auto* selected = clip(id);
        if (!selected || source_in < 0 || source_out <= source_in)
            return false;
        auto candidate = workingCopy();
        candidate.execute(
            Trim{id, TrimEdge::Left, source_in - selected->source_in, TrimMode::Fixed, {id}, true, auto_crossfade});
        if (candidate.last_error_)
            return false;
        const auto* adjusted = candidate.clip(id);
        candidate.execute(
            Trim{id, TrimEdge::Right, source_out - adjusted->source_out, TrimMode::Fixed, {id}, true, auto_crossfade});
        return !candidate.last_error_ && publish(candidate);
    }
    bool split(Id id, Time at) {
        return apply(Split{{id}, at, true}, revision_).status == CommandStatus::Applied;
    }
    bool remove(Id id, bool ripple) {
        const EditCommand command =
            ripple ? EditCommand{RippleRemoveClips{{id}, true}} : EditCommand{LiftClips{{id}, true}};
        return apply(command, revision_).status == CommandStatus::Applied;
    }
    [[nodiscard]] Time snap(Time requested, Id moving, Time tolerance) const {
        Time best = requested;
        Time distance = tolerance + 1;
        const auto* selected = clip(moving);
        auto consider = [&](Time candidate) {
            const Time delta = candidate > requested ? candidate - requested : requested - candidate;
            if (delta <= tolerance && delta < distance) {
                best = candidate;
                distance = delta;
            }
        };
        consider(0);
        consider(playhead_);
        for (const auto& c : clips_) {
            if (selected && linked(c, *selected))
                continue;
            consider(c.start);
            consider(c.end());
            if (const auto* a = asset(c.asset))
                for (const auto& marker : a->markers) {
                    const Time time = static_cast<Time>(marker.time_ms) * 1000;
                    if (time >= c.source_in && time <= c.source_out)
                        consider(c.start + time - c.source_in);
                }
        }
        return best;
    }
    [[nodiscard]] bool canUndo() const {
        return cursor_ > 0;
    }
    [[nodiscard]] bool canRedo() const {
        return cursor_ < history_.size();
    }
    bool undo() {
        if (!canUndo() || revision_ == (std::numeric_limits<Revision>::max)())
            return false;
        const auto& command = history_[--cursor_];
        restoreSourceBindings(command.sources_before);
        restoreInputMixes(command.mixes_before);
        apply(command.after, command.before);
        restoreImportedDefaults(command.sources_before, command.mixes_before);
        patchEntities(transitions_, command.transitions_after, command.transitions_before);
        order(transitions_);
        patchTracks(command.tracks_after, command.tracks_before, command.order_before);
        result_range_ = command.range_before;
        patchEntities(spacers_, command.spacers_after, command.spacers_before);
        timeline_end_ = command.end_before;
        output_fps_ = command.fps_before;
        output_width_ = command.width_before;
        output_height_ = command.height_before;
        if (!clip(selection_))
            selection_ = 0;
        ++revision_;
        snapshot_cache_.reset();
        seek(playhead_);
        return true;
    }
    bool redo() {
        if (!canRedo() || revision_ == (std::numeric_limits<Revision>::max)())
            return false;
        const auto& command = history_[cursor_++];
        restoreSourceBindings(command.sources_after);
        restoreInputMixes(command.mixes_after);
        apply(command.before, command.after);
        restoreImportedDefaults(command.sources_after, command.mixes_after);
        patchEntities(transitions_, command.transitions_before, command.transitions_after);
        order(transitions_);
        patchTracks(command.tracks_before, command.tracks_after, command.order_after);
        result_range_ = command.range_after;
        patchEntities(spacers_, command.spacers_before, command.spacers_after);
        timeline_end_ = command.end_after;
        output_fps_ = command.fps_after;
        output_width_ = command.width_after;
        output_height_ = command.height_after;
        if (!clip(selection_))
            selection_ = 0;
        ++revision_;
        snapshot_cache_.reset();
        seek(playhead_);
        return true;
    }

  private:
    CommandResult rejected(EditErrorCode code, std::vector<Id> ids = {}) const {
        return {CommandStatus::Rejected, revision_, EditError{code, std::move(ids), {}}, {}, {}};
    }
    void fail(EditErrorCode code, std::vector<Id> ids = {}) {
        if (!last_error_)
            last_error_ = EditError{code, std::move(ids), {}};
    }
    static bool addTime(Time left, Time right, Time& result) {
        if ((right > 0 && left > (std::numeric_limits<Time>::max)() - right) ||
            (right < 0 && left < (std::numeric_limits<Time>::min)() - right))
            return false;
        result = left + right;
        return true;
    }
    Workspace workingCopy() const {
        Workspace value;
        value.next_id_ = next_id_;
        value.monitoring_revision_ = monitoring_revision_;
        value.selection_ = selection_;
        value.playhead_ = playhead_;
        value.assets_ = assets_;
        value.tracks_ = tracks_;
        value.clips_ = clips_;
        value.transitions_ = transitions_;
        value.revision_ = revision_;
        value.result_range_ = result_range_;
        value.spacers_ = spacers_;
        value.timeline_end_ = timeline_end_;
        value.locked_tracks_ = locked_tracks_;
        value.output_fps_ = output_fps_;
        value.output_width_ = output_width_;
        value.output_height_ = output_height_;
        value.source_version_high_watermark_ = source_version_high_watermark_;
        value.candidate_mode_ = true;
        return value;
    }
    [[nodiscard]] std::vector<Id> targets(const std::vector<Id>& requested, bool expand) {
        for (const auto id : requested) {
            const auto* selected = clip(id);
            if (!selected) {
                fail(EditErrorCode::InvalidTarget, {id});
                return {};
            }
        }
        return ExpandClipTargetIds(clips_, requested, expand);
    }
    static bool contains(const std::vector<Id>& ids, Id id) {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    }
    void detachPartialGroups(const std::vector<Id>& ids) {
        std::set<Id> partial;
        for (const auto& selected : clips_)
            if (contains(ids, selected.id) && selected.group &&
                std::any_of(clips_.begin(), clips_.end(), [&](const auto& other) {
                    return other.group == selected.group && !contains(ids, other.id);
                }))
                partial.insert(selected.group);
        for (auto& selected : clips_)
            if (contains(ids, selected.id) && partial.contains(selected.group))
                selected.group = 0;
    }
    bool checkLinkedSuffix(Time start, const std::vector<Id>& excluded = {}) {
        std::map<Id, bool> shifted_groups;
        for (const auto& clip : clips_) {
            if (!clip.group || contains(excluded, clip.id))
                continue;
            const auto [position, added] = shifted_groups.emplace(clip.group, clip.start >= start);
            if (!added && position->second != (clip.start >= start)) {
                fail(EditErrorCode::LinkedScopeRequired, {clip.id});
                return false;
            }
        }
        return true;
    }
    bool checkLocks(const EditSnapshot& before) {
        std::vector<Id> affected;
        for (const auto locked : before.locked_track_ids) {
            const auto previous = std::find_if(before.tracks.begin(), before.tracks.end(),
                                               [locked](const auto& track) { return track.id == locked; });
            const auto current = std::find_if(tracks_.begin(), tracks_.end(),
                                              [locked](const auto& track) { return track.id == locked; });
            bool changed = previous == before.tracks.end() || current == tracks_.end();
            if (previous == before.tracks.end() && current == tracks_.end())
                continue;
            if (!changed) {
                changed = *previous != *current;
                for (auto other = before.tracks.begin(); other != before.tracks.end() && !changed; ++other) {
                    if (other == previous)
                        continue;
                    const auto retained = std::find_if(tracks_.begin(), tracks_.end(),
                                                       [&](const auto& track) { return track.id == other->id; });
                    if (retained != tracks_.end() && (other < previous) != (retained < current))
                        changed = true;
                }
            }
            const auto same = [locked](const auto& left, const auto& right) {
                for (const auto& value : left)
                    if (value.track == locked) {
                        const auto found = std::find_if(right.begin(), right.end(),
                                                        [&](const auto& other) { return other.id == value.id; });
                        if (found == right.end() || *found != value)
                            return false;
                    }
                for (const auto& value : right)
                    if (value.track == locked && std::none_of(left.begin(), left.end(), [&](const auto& other) {
                            return other.id == value.id && other.track == locked;
                        }))
                        return false;
                return true;
            };
            if (changed || !same(before.clips, clips_) || !same(before.spacers, spacers_) ||
                !same(before.junctions, transitions_))
                affected.push_back(locked);
        }
        if (affected.empty())
            return true;
        fail(EditErrorCode::TrackLocked, std::move(affected));
        return false;
    }
    Track* mutableTrack(Id id) {
        const auto found = std::find_if(tracks_.begin(), tracks_.end(), [id](const auto& t) { return t.id == id; });
        return found == tracks_.end() ? nullptr : &*found;
    }
    Clip* mutableClip(Id id) {
        const auto found = std::find_if(clips_.begin(), clips_.end(), [id](const auto& c) { return c.id == id; });
        return found == clips_.end() ? nullptr : &*found;
    }
    bool fitFades(Clip& clip, std::optional<FadeEdge> edited = {}) {
        if (clip.fade_in.duration_us < 0 || clip.fade_out.duration_us < 0 ||
            !engine::EvaluateCurve(clip.fade_in.curve, 0) || !engine::EvaluateCurve(clip.fade_out.curve, 0)) {
            fail(EditErrorCode::InvalidCurve, {clip.id});
            return false;
        }
        const auto duration = clip.duration();
        clip.fade_in.duration_us = std::min(clip.fade_in.duration_us, duration);
        clip.fade_out.duration_us = std::min(clip.fade_out.duration_us, duration);
        if (clip.fade_in.duration_us <= duration - clip.fade_out.duration_us)
            return true;
        if (edited == FadeEdge::In) {
            clip.fade_in.duration_us = duration - clip.fade_out.duration_us;
        } else if (edited == FadeEdge::Out) {
            clip.fade_out.duration_us = duration - clip.fade_in.duration_us;
        } else {
            Time total = 0;
            if (!addTime(clip.fade_in.duration_us, clip.fade_out.duration_us, total)) {
                fail(EditErrorCode::InvalidTime, {clip.id});
                return false;
            }
            const auto incoming = scaleRatio(clip.fade_in.duration_us, duration, total);
            if (!incoming) {
                fail(EditErrorCode::InvalidTime, {clip.id});
                return false;
            }
            clip.fade_in.duration_us = *incoming;
            clip.fade_out.duration_us = duration - *incoming;
        }
        return true;
    }
    Transition* mutableJunction(Id id) {
        const auto found =
            std::find_if(transitions_.begin(), transitions_.end(), [id](const auto& item) { return item.id == id; });
        return found == transitions_.end() ? nullptr : &*found;
    }
    Time quantizeBoundary(Time requested, bool audio) const {
        return (audio ? AudioSampleGrid::nearestSample(requested) : output_fps_.nearestFrame(requested))
            .value_or(requested);
    }
    bool audioOperation(const std::vector<Id>& ids) const {
        return ClipTargetsUseSamples(clips_, tracks_, ids);
    }
    std::optional<Time> gridBoundary(Time index, bool audio) const {
        return audio ? AudioSampleGrid::sampleTime(index) : output_fps_.frameTime(index);
    }
    std::optional<Time> gridIndex(Time time, bool audio) const {
        return audio ? AudioSampleGrid::sampleIndex(time) : output_fps_.frameIndex(time);
    }
    std::optional<Time> boundedBoundary(Time requested, Time lower, Time upper, bool audio) const {
        return BoundedGridTime(requested, lower, upper, output_fps_, audio);
    }
    void execute(const SetJunctionWindow& command) {
        auto* junction = mutableJunction(command.junction_id);
        if (!junction) {
            fail(EditErrorCode::InvalidTarget, {command.junction_id});
            return;
        }
        const auto* a = clip(junction->outgoing);
        const auto* b = clip(junction->incoming);
        if (!a || !b || command.span.in_us < b->start || command.span.out_us > a->end() ||
            command.span.out_us <= command.span.in_us) {
            fail(EditErrorCode::InvalidTime, {command.junction_id});
            return;
        }
        const auto* track = mutableTrack(a->track);
        const auto from =
            boundedBoundary(command.span.in_us, b->start, a->end(), track && track->type == TrackType::Audio);
        const auto to =
            boundedBoundary(command.span.out_us, b->start, a->end(), track && track->type == TrackType::Audio);
        if (!track || !from || !to || *from >= *to) {
            fail(EditErrorCode::InvalidTime, {command.junction_id});
            return;
        }
        junction->kind = TransitionKind::Crossfade;
        junction->anchor = command.anchor;
        junction->in_us = command.anchor == JunctionAnchor::FullOverlap ? b->start : *from;
        junction->out_us = command.anchor == JunctionAnchor::FullOverlap ? a->end() : *to;
        junction->incoming_anchor_us = b->start;
    }
    void execute(const SetJunctionCurve& command) {
        auto* junction = mutableJunction(command.junction_id);
        if (!junction)
            fail(EditErrorCode::InvalidTarget, {command.junction_id});
        else if (!engine::EvaluateCurve(command.curve, 0))
            fail(EditErrorCode::InvalidCurve, {command.junction_id});
        else
            junction->curve = command.curve;
    }
    void execute(const SetAudioLaw& command) {
        auto* junction = mutableJunction(command.junction_id);
        const auto* track = junction ? mutableTrack(junction->track) : nullptr;
        if (!junction || !track || track->type != TrackType::Audio)
            fail(EditErrorCode::WrongTrackKind, {command.junction_id});
        else if (command.law != AudioGainLaw::EqualGain && command.law != AudioGainLaw::EqualPower)
            fail(EditErrorCode::InvalidCurve, {command.junction_id});
        else
            junction->audio_law = command.law;
    }
    void execute(const CrossfadeAtCut& command) {
        const auto* outgoing = clip(command.outgoing);
        const auto* incoming = clip(command.incoming);
        if (!outgoing || !incoming || outgoing->id == incoming->id || outgoing->track != incoming->track ||
            outgoing->end() != incoming->start) {
            fail(EditErrorCode::InvalidTarget, {command.outgoing, command.incoming});
            return;
        }
        const auto left = targets({command.outgoing}, command.expand_linked);
        const auto right = targets({command.incoming}, command.expand_linked);
        if (last_error_)
            return;
        auto ids = left;
        ids.insert(ids.end(), right.begin(), right.end());
        for (const auto id : ids)
            if (trackLocked(clip(id)->track)) {
                fail(EditErrorCode::TrackLocked, {clip(id)->track});
                return;
            }
        const bool audio = audioOperation(ids);
        const auto units = audio ? AudioSampleGrid::nearestSampleIndex(command.duration_us)
                                 : output_fps_.nearestFrameIndex(command.duration_us);
        const auto cut = incoming->start;
        if (!units || *units <= 0 || quantizeBoundary(cut, audio) != cut) {
            fail(EditErrorCode::InvalidTime, ids);
            return;
        }
        const auto before = audio ? AudioSampleGrid::step(cut, -(*units / 2)) : output_fps_.step(cut, -(*units / 2));
        const auto after =
            audio ? AudioSampleGrid::step(cut, *units - *units / 2) : output_fps_.step(cut, *units - *units / 2);
        if (!before || !after || *before > cut || *after <= cut) {
            fail(EditErrorCode::InvalidTime, ids);
            return;
        }
        const auto earlier = cut - *before;
        const auto later = *after - cut;
        std::vector<std::pair<Id, Id>> pairs;
        std::set<Id> matched;
        for (const auto id : left) {
            const auto* a = clip(id);
            const Clip* b = nullptr;
            for (const auto other : right)
                if (clip(other)->track == a->track) {
                    if (b) {
                        fail(EditErrorCode::LinkedScopeRequired, ids);
                        return;
                    }
                    b = clip(other);
                }
            if (!b || a->id == b->id || a->end() != cut || b->start != cut || !matched.insert(b->id).second) {
                fail(EditErrorCode::LinkedScopeRequired, ids);
                return;
            }
            if (a->fade_out.duration_us || b->fade_in.duration_us) {
                fail(EditErrorCode::TransitionBoundaryConflict, {a->id, b->id});
                return;
            }
            const auto bounds = [this](const Clip& item) {
                const auto* source = asset(item.asset);
                Span span{0, source->duration};
                if (item.stream && source->source_descriptor)
                    for (const auto& stream : source->source_descriptor->streams)
                        if (stream.ref.stream_identity == item.stream->stream_identity &&
                            stream.ref.container_index == item.stream->container_index &&
                            stream.ref.kind == item.stream->kind)
                            span = stream.source_span;
                return span;
            };
            Time source_out = 0;
            const auto a_bounds = bounds(*a);
            const auto b_bounds = bounds(*b);
            if (!addTime(a->source_out, later, source_out) || source_out > a_bounds.out_us ||
                earlier > b->source_in - b_bounds.in_us) {
                fail(EditErrorCode::SourceBounds, {a->id, b->id});
                return;
            }
            if (*before <= a->start || *after >= b->end()) {
                fail(EditErrorCode::UnsupportedOverlap, {a->id, b->id});
                return;
            }
            pairs.emplace_back(a->id, b->id);
        }
        if (matched.size() != right.size()) {
            fail(EditErrorCode::LinkedScopeRequired, ids);
            return;
        }
        if (!command.expand_linked)
            detachPartialGroups(ids);
        for (const auto [left_id, right_id] : pairs) {
            auto* a = mutableClip(left_id);
            auto* b = mutableClip(right_id);
            a->source_out += later;
            b->source_in -= earlier;
            b->start = *before;
            Transition junction{a->id, b->id, TransitionKind::Crossfade, *after - *before};
            junction.track = a->track;
            junction.in_us = *before;
            junction.out_us = *after;
            junction.cut_us = cut;
            junction.incoming_anchor_us = *before;
            transitions_.push_back(std::move(junction));
        }
    }
    void execute(const RemoveOverlap& command) {
        const auto* selected = mutableJunction(command.junction_id);
        if (!selected) {
            fail(EditErrorCode::InvalidTarget, {command.junction_id});
            return;
        }
        auto cut = selected->cut_us;
        const auto left = targets({selected->outgoing}, command.expand_linked);
        const auto right = targets({selected->incoming}, command.expand_linked);
        if (last_error_)
            return;
        auto ids = left;
        ids.insert(ids.end(), right.begin(), right.end());
        for (const auto id : ids)
            if (trackLocked(clip(id)->track)) {
                fail(EditErrorCode::TrackLocked, {clip(id)->track});
                return;
            }
        const bool audio = audioOperation(ids);
        const auto* lead_outgoing = clip(selected->outgoing);
        const auto* lead_incoming = clip(selected->incoming);
        if (selected->kind == TransitionKind::Crossfade && (cut < lead_incoming->start || cut > lead_outgoing->end())) {
            const auto midpoint = selected->in_us + (selected->out_us - selected->in_us) / 2;
            const auto boundary = boundedBoundary(midpoint, lead_incoming->start, lead_outgoing->end(), audio);
            if (!boundary) {
                fail(EditErrorCode::InvalidTime, ids);
                return;
            }
            cut = *boundary;
        }
        if (quantizeBoundary(cut, audio) != cut) {
            fail(EditErrorCode::InvalidTime, ids);
            return;
        }
        std::vector<std::pair<Id, Id>> pairs;
        std::set<Id> matched;
        std::set<Id> removed;
        for (const auto id : left) {
            const auto* a = clip(id);
            const Clip* b = nullptr;
            for (const auto other : right)
                if (clip(other)->track == a->track) {
                    if (b) {
                        fail(EditErrorCode::LinkedScopeRequired, ids);
                        return;
                    }
                    b = clip(other);
                }
            const auto junction = std::find_if(transitions_.begin(), transitions_.end(), [&](const auto& value) {
                return b && value.outgoing == a->id && value.incoming == b->id;
            });
            if (!b || a->id == b->id || !matched.insert(b->id).second || junction == transitions_.end()) {
                fail(EditErrorCode::LinkedScopeRequired, ids);
                return;
            }
            if (cut < b->start || cut > a->end() || cut <= a->start || cut >= b->end()) {
                fail(EditErrorCode::InvalidTime, {a->id, b->id});
                return;
            }
            const auto fadeFits = [](const Clip& item, Time duration) {
                return item.fade_in.duration_us <= duration &&
                       item.fade_out.duration_us <= duration - item.fade_in.duration_us;
            };
            if (!fadeFits(*a, cut - a->start) || !fadeFits(*b, b->end() - cut)) {
                fail(EditErrorCode::TransitionBoundaryConflict, {a->id, b->id});
                return;
            }
            pairs.emplace_back(a->id, b->id);
            removed.insert(junction->id);
        }
        if (matched.size() != right.size()) {
            fail(EditErrorCode::LinkedScopeRequired, ids);
            return;
        }
        if (!command.expand_linked)
            detachPartialGroups(ids);
        for (const auto [left_id, right_id] : pairs) {
            auto* a = mutableClip(left_id);
            auto* b = mutableClip(right_id);
            a->source_out = a->source_in + (cut - a->start);
            b->source_in += cut - b->start;
            b->start = cut;
        }
        std::erase_if(transitions_, [&](const auto& junction) { return removed.contains(junction.id); });
    }
    void execute(const SetHardCut& command) {
        auto* junction = mutableJunction(command.junction_id);
        if (!junction) {
            fail(EditErrorCode::InvalidTarget, {command.junction_id});
            return;
        }
        const auto* a = clip(junction->outgoing);
        const auto* b = clip(junction->incoming);
        if (!a || !b || command.cut_us < b->start || command.cut_us > a->end()) {
            fail(EditErrorCode::InvalidTime, {command.junction_id});
            return;
        }
        const auto* track = mutableTrack(a->track);
        if (!track) {
            fail(EditErrorCode::InvalidTarget, {command.junction_id});
            return;
        }
        const auto cut = boundedBoundary(command.cut_us, b->start, a->end(), track->type == TrackType::Audio);
        if (!cut) {
            fail(EditErrorCode::InvalidTime, {command.junction_id});
            return;
        }
        junction->kind = TransitionKind::HardCut;
        junction->cut_us = *cut;
        junction->anchor = JunctionAnchor::Custom;
        junction->incoming_anchor_us = b->start;
    }
    static std::optional<Time> scaleRatio(Time value, Time multiplier, Time divisor) {
        if (value < 0 || multiplier < 0 || divisor <= 0)
            return std::nullopt;
        uint64_t quotient = 0;
        uint64_t remainder = 0;
        const auto d = static_cast<uint64_t>(divisor);
        const auto m = static_cast<uint64_t>(multiplier);
        constexpr auto limit = static_cast<uint64_t>((std::numeric_limits<Time>::max)());
        for (int bit = 63; bit >= 0; --bit) {
            if (quotient > limit / 2)
                return std::nullopt;
            quotient *= 2;
            remainder *= 2;
            if (remainder >= d) {
                remainder -= d;
                if (quotient == limit)
                    return std::nullopt;
                ++quotient;
            }
            if ((static_cast<uint64_t>(value) >> bit) & 1u) {
                if (m / d > limit - quotient)
                    return std::nullopt;
                quotient += m / d;
                const auto add = m % d;
                if (remainder >= d - add) {
                    remainder -= d - add;
                    if (quotient == limit)
                        return std::nullopt;
                    ++quotient;
                } else {
                    remainder += add;
                }
            }
        }
        return static_cast<Time>(quotient);
    }
    void execute(const CopyJunctionToLinked& command) {
        const auto* found = mutableJunction(command.source_junction_id);
        if (!found) {
            fail(EditErrorCode::InvalidTarget, {command.source_junction_id});
            return;
        }
        const auto source = *found;
        const auto* source_a = clip(source.outgoing);
        const auto* source_b = clip(source.incoming);
        if (!source_a || !source_b || !source_a->group || !source_b->group) {
            fail(EditErrorCode::InvalidTarget, {source.id});
            return;
        }
        const auto source_duration = source_a->end() - source_b->start;
        for (const auto id : command.targets) {
            auto* target = mutableJunction(id);
            const auto* a = target ? clip(target->outgoing) : nullptr;
            const auto* b = target ? clip(target->incoming) : nullptr;
            if (!target || !a || !b || a->group != source_a->group || b->group != source_b->group) {
                fail(EditErrorCode::InvalidTarget, {id});
                return;
            }
            const auto duration = a->end() - b->start;
            const auto start = scaleRatio(source.in_us - source_b->start, duration, source_duration);
            const auto end = scaleRatio(source.out_us - source_b->start, duration, source_duration);
            const auto cut = scaleRatio(source.cut_us - source_b->start, duration, source_duration);
            if ((source.kind == TransitionKind::Crossfade && (!start || !end)) ||
                (source.kind == TransitionKind::HardCut && !cut)) {
                fail(EditErrorCode::InvalidTime, {id});
                return;
            }
            target->kind = source.kind;
            target->curve = source.curve;
            target->audio_law = source.audio_law;
            target->anchor = JunctionAnchor::Custom;
            target->incoming_anchor_us = b->start;
            if (source.kind == TransitionKind::HardCut) {
                target->cut_us = b->start + *cut;
            } else {
                target->in_us = b->start + *start;
                target->out_us = b->start + *end;
                if (*end <= *start) {
                    target->kind = TransitionKind::HardCut;
                    target->cut_us = target->in_us;
                }
            }
        }
    }
    bool normalizeJunctions() {
        std::vector<Transition> retained;
        for (auto junction : transitions_) {
            const auto* a = clip(junction.outgoing);
            const auto* b = clip(junction.incoming);
            if (!a || !b || a->track != b->track || a->end() <= b->start)
                continue;
            if (a->start >= b->start || a->end() >= b->end()) {
                fail(EditErrorCode::UnsupportedOverlap, {junction.outgoing, junction.incoming});
                return false;
            }
            const auto overlap = a->end() - b->start;
            const auto previous_anchor = junction.incoming_anchor_us ? junction.incoming_anchor_us : junction.in_us;
            const auto midpoint = junction.in_us + (junction.out_us - junction.in_us) / 2;
            if (junction.kind == TransitionKind::HardCut) {
                const auto offset = std::clamp(junction.cut_us - previous_anchor, Time{0}, overlap);
                junction.cut_us = b->start + offset;
            } else if (junction.anchor == JunctionAnchor::FullOverlap) {
                junction.in_us = b->start;
                junction.out_us = a->end();
            } else {
                junction.in_us = b->start + std::clamp(junction.in_us - previous_anchor, Time{0}, overlap);
                junction.out_us = b->start + std::clamp(junction.out_us - previous_anchor, Time{0}, overlap);
                if (junction.out_us <= junction.in_us) {
                    junction.kind = TransitionKind::HardCut;
                    junction.cut_us = b->start + std::clamp(midpoint - previous_anchor, Time{0}, overlap);
                }
            }
            junction.incoming_anchor_us = b->start;
            junction.duration = overlap;
            junction.track = a->track;
            if (!junction.id) {
                junction.id = nextId();
                mutableClip(a->id)->fade_out = {};
                mutableClip(b->id)->fade_in = {};
            }
            retained.push_back(std::move(junction));
        }
        transitions_ = std::move(retained);
        const Clip* previous = nullptr;
        const Clip* penultimate = nullptr;
        for (const auto& item : clips_) {
            if (!previous || previous->track != item.track) {
                penultimate = nullptr;
                previous = &item;
                continue;
            }
            if (previous->end() > item.start) {
                if (previous->start >= item.start || previous->end() >= item.end() ||
                    (penultimate && penultimate->end() > item.start)) {
                    fail(EditErrorCode::UnsupportedOverlap, {previous->id, item.id});
                    return false;
                }
                const auto count = std::count_if(transitions_.begin(), transitions_.end(), [&](const auto& junction) {
                    return junction.outgoing == previous->id && junction.incoming == item.id;
                });
                if (count > 1) {
                    fail(EditErrorCode::InvalidTarget, {previous->id, item.id});
                    return false;
                }
                if (count == 0) {
                    Transition junction{previous->id, item.id,
                                        auto_crossfade_ ? TransitionKind::Crossfade : TransitionKind::HardCut,
                                        previous->end() - item.start};
                    junction.id = nextId();
                    junction.track = item.track;
                    junction.in_us = item.start;
                    junction.out_us = previous->end();
                    junction.incoming_anchor_us = item.start;
                    const auto* track = mutableTrack(item.track);
                    junction.cut_us = std::clamp(
                        quantizeBoundary(item.start + junction.duration / 2, track->type == TrackType::Audio),
                        item.start, previous->end());
                    transitions_.push_back(std::move(junction));
                    mutableClip(previous->id)->fade_out = {};
                    mutableClip(item.id)->fade_in = {};
                }
            }
            penultimate = previous;
            previous = &item;
        }
        return !last_error_;
    }
    static std::vector<Span> unite(std::vector<Span> intervals) {
        std::sort(intervals.begin(), intervals.end(), [](const auto& a, const auto& b) { return a.in_us < b.in_us; });
        std::vector<Span> result;
        for (const auto interval : intervals) {
            if (result.empty() || interval.in_us > result.back().out_us)
                result.push_back(interval);
            else
                result.back().out_us = std::max(result.back().out_us, interval.out_us);
        }
        return result;
    }
    static Time mapRemoval(Time time, const std::vector<Span>& intervals) {
        Time removed = 0;
        for (const auto interval : intervals) {
            if (time < interval.in_us)
                break;
            removed += std::min(time, interval.out_us) - interval.in_us;
            if (time < interval.out_us)
                break;
        }
        return time - removed;
    }
    void mapRange(const std::vector<Span>& intervals) {
        result_range_.in_us = mapRemoval(result_range_.in_us, intervals);
        if (result_range_.out_mode == ResultOutMode::Fixed)
            result_range_.out_us = mapRemoval(result_range_.out_us, intervals);
    }
    void removeTargets(const std::vector<Id>& requested, bool expand, bool ripple) {
        const auto ids = targets(requested, expand);
        if (last_error_ || ids.empty())
            return;
        std::vector<Span> intervals;
        for (const auto& clip : clips_)
            if (contains(ids, clip.id))
                intervals.push_back({clip.start, clip.end()});
        intervals = unite(std::move(intervals));
        if (ripple) {
            for (const auto& retained : clips_)
                if (!contains(ids, retained.id))
                    for (const auto interval : intervals)
                        if (retained.start < interval.out_us && retained.end() > interval.in_us) {
                            fail(EditErrorCode::RippleConflict, {retained.id});
                            return;
                        }
            for (const auto& spacer : spacers_)
                for (const auto interval : intervals)
                    if (spacer.start_us < interval.out_us && spacer.end() > interval.in_us) {
                        fail(EditErrorCode::RippleConflict, {spacer.id});
                        return;
                    }
            for (const auto interval : intervals)
                if (!checkLinkedSuffix(interval.out_us, ids))
                    return;
        }
        std::erase_if(clips_, [&ids](const auto& clip) { return contains(ids, clip.id); });
        std::erase_if(transitions_,
                      [&ids](const auto& t) { return contains(ids, t.outgoing) || contains(ids, t.incoming); });
        if (ripple) {
            for (auto& spacer : spacers_)
                spacer.start_us = mapRemoval(spacer.start_us, intervals);
            for (auto& clip : clips_)
                clip.start = mapRemoval(clip.start, intervals);
            for (auto& junction : transitions_) {
                junction.in_us = mapRemoval(junction.in_us, intervals);
                junction.out_us = mapRemoval(junction.out_us, intervals);
                junction.cut_us = mapRemoval(junction.cut_us, intervals);
                junction.incoming_anchor_us = mapRemoval(junction.incoming_anchor_us, intervals);
            }
            mapRange(intervals);
        }
        if (contains(ids, selection_))
            selection_ = 0;
    }
    void execute(const LiftClips& command) {
        removeTargets(command.targets, command.expand_linked, false);
    }
    void execute(const RippleRemoveClips& command) {
        removeTargets(command.targets, command.expand_linked, true);
    }
    void execute(const Split& input) {
        splitAt(input);
    }
    void splitAt(const Split& input, std::optional<bool> operation_audio = {}) {
        auto command = input;
        auto requested = command.targets;
        if (requested.empty())
            for (const auto& clip : clips_)
                if (clip.start < command.at_us && command.at_us < clip.end())
                    requested.push_back(clip.id);
        const auto ids = targets(requested, command.expand_linked);
        if (last_error_)
            return;
        command.at_us = quantizeBoundary(command.at_us, operation_audio.value_or(audioOperation(ids)));
        for (const auto& junction : transitions_) {
            const auto* incoming = clip(junction.incoming);
            const auto* outgoing = clip(junction.outgoing);
            if (incoming && outgoing && incoming->start < command.at_us && command.at_us < outgoing->end() &&
                (contains(ids, outgoing->id) || contains(ids, incoming->id))) {
                fail(EditErrorCode::TransitionBoundaryConflict, {junction.id});
                return;
            }
        }
        for (const auto& clip : clips_) {
            if (!contains(ids, clip.id) || command.at_us <= clip.start || command.at_us >= clip.end())
                continue;
            if (command.at_us - clip.start < clip.fade_in.duration_us ||
                clip.end() - command.at_us < clip.fade_out.duration_us) {
                fail(EditErrorCode::TransitionBoundaryConflict, {clip.id});
                return;
            }
        }
        if (!command.expand_linked) {
            std::vector<Id> splitting;
            for (const auto& clip : clips_)
                if (contains(ids, clip.id) && clip.start < command.at_us && command.at_us < clip.end())
                    splitting.push_back(clip.id);
            detachPartialGroups(splitting);
        }
        std::vector<Clip> tails;
        std::map<Id, Id> groups;
        std::map<Id, Id> tail_ids;
        for (auto& clip : clips_) {
            if (!contains(ids, clip.id) || command.at_us <= clip.start || command.at_us >= clip.end())
                continue;
            Clip tail = clip;
            tail.id = nextId();
            if (clip.group) {
                auto& tail_group = groups[clip.group];
                if (!tail_group)
                    tail_group = nextId();
                tail.group = tail_group;
            }
            tail.start = command.at_us;
            tail.source_in += command.at_us - clip.start;
            clip.source_out = tail.source_in;
            clip.fade_out = {};
            tail.fade_in = {};
            tail_ids[clip.id] = tail.id;
            tails.push_back(std::move(tail));
        }
        for (auto& junction : transitions_)
            if (tail_ids.contains(junction.outgoing))
                junction.outgoing = tail_ids.at(junction.outgoing);
        clips_.insert(clips_.end(), tails.begin(), tails.end());
    }
    void execute(const Move& input) {
        auto command = input;
        auto_crossfade_ = command.auto_crossfade;
        const auto ids = targets(command.targets, command.expand_linked);
        if (last_error_ || ids.empty())
            return;
        if (command.delta_us == 0 && command.target_tracks.empty() && command.new_tracks.empty())
            return;
        const auto* lead = clip(command.targets.front());
        Time requested_start = 0;
        if (!lead || !addTime(lead->start, command.delta_us, requested_start) || requested_start < 0) {
            fail(EditErrorCode::InvalidTime, ids);
            return;
        }
        const bool audio = audioOperation(ids);
        const auto start_index =
            audio ? AudioSampleGrid::nearestSampleIndex(lead->start) : output_fps_.nearestFrameIndex(lead->start);
        const auto target_start = quantizeBoundary(requested_start, audio);
        const auto target_index =
            audio ? AudioSampleGrid::nearestSampleIndex(target_start) : output_fps_.nearestFrameIndex(target_start);
        const auto index_delta = start_index && target_index ? *target_index - *start_index : 0;
        command.delta_us = target_start - lead->start;
        if (command.delta_us == 0 && command.target_tracks.empty() && command.new_tracks.empty())
            return;
        if (!command.expand_linked)
            detachPartialGroups(ids);
        std::map<Id, Id> new_tracks;
        for (auto track : command.new_tracks) {
            const auto temporary = track.id;
            track.id = nextId();
            if (!track.id)
                return;
            new_tracks[temporary] = track.id;
            if (command.new_video_front && track.type == TrackType::Video)
                tracks_.insert(tracks_.begin(), std::move(track));
            else if (track.type == TrackType::Video)
                tracks_.insert(std::find_if(tracks_.begin(), tracks_.end(),
                                            [](const auto& value) { return value.type == TrackType::Audio; }),
                               std::move(track));
            else
                tracks_.push_back(std::move(track));
        }
        Time suffix = 0;
        for (const auto id : ids)
            suffix = std::max(suffix, clip(id)->end());
        if (command.ripple) {
            if (command.delta_us != 0 && !checkLinkedSuffix(suffix, ids))
                return;
            for (const auto& item : clips_)
                if (!contains(ids, item.id) && item.start < suffix && item.end() > suffix) {
                    fail(EditErrorCode::RippleConflict, {item.id});
                    return;
                }
            for (auto& spacer : spacers_) {
                if (spacer.start_us < suffix && spacer.end() > suffix) {
                    fail(EditErrorCode::RippleConflict, {spacer.id});
                    return;
                }
                if (spacer.start_us >= suffix &&
                    (!addTime(spacer.start_us, command.delta_us, spacer.start_us) || spacer.start_us < 0)) {
                    fail(EditErrorCode::InvalidTime, {spacer.id});
                    return;
                }
            }
        }
        for (auto& clip : clips_) {
            const bool selected = contains(ids, clip.id);
            if (!selected && (!command.ripple || clip.start < suffix))
                continue;
            Time start = 0;
            if (!addTime(clip.start, command.delta_us, start) || start < 0) {
                fail(EditErrorCode::InvalidTime, {clip.id});
                return;
            }
            const auto old_end = clip.end();
            // Canonical intervals can differ by a microsecond. Preserve index spans;
            // legacy off-grid intervals instead retain their original source window.
            if (start_index && target_index && quantizeBoundary(clip.start, audio) == clip.start &&
                quantizeBoundary(old_end, audio) == old_end) {
                const auto grid_start =
                    audio ? AudioSampleGrid::step(clip.start, index_delta) : output_fps_.step(clip.start, index_delta);
                const auto grid_end =
                    audio ? AudioSampleGrid::step(old_end, index_delta) : output_fps_.step(old_end, index_delta);
                Time source_out = 0;
                if (!grid_start || !grid_end || *grid_end <= *grid_start ||
                    !addTime(clip.source_in, *grid_end - *grid_start, source_out)) {
                    fail(EditErrorCode::InvalidTime, {clip.id});
                    return;
                }
                start = *grid_start;
                clip.source_out = source_out;
            }
            clip.start = start;
            if (!selected)
                continue;
            for (const auto& [clip_id, requested_track] : command.target_tracks)
                if (clip.id == clip_id) {
                    const auto target_id =
                        new_tracks.contains(requested_track) ? new_tracks.at(requested_track) : requested_track;
                    const auto* current = mutableTrack(clip.track);
                    const auto* destination = mutableTrack(target_id);
                    if (!current || !destination || current->type != destination->type) {
                        fail(EditErrorCode::WrongTrackKind, {clip.id, target_id});
                        return;
                    }
                    clip.track = target_id;
                }
        }
    }
    void execute(const SetResultRange& command) {
        const auto total = duration();
        if (command.range.in_us < 0 || command.range.in_us > total ||
            (command.range.out_mode == ResultOutMode::Fixed &&
             (command.range.out_us < command.range.in_us || command.range.out_us > total))) {
            fail(EditErrorCode::InvalidTime);
            return;
        }
        result_range_ = command.range;
        if (result_range_.out_mode == ResultOutMode::Fixed && result_range_.out_us == total)
            result_range_.out_mode = ResultOutMode::FollowTimelineEnd;
    }
    void execute(const SetTimelineEnd& command) {
        if ((command.value.mode != TimelineEndMode::FollowContentEnd &&
             command.value.mode != TimelineEndMode::FixedEnd) ||
            command.value.end_us < 0) {
            fail(EditErrorCode::InvalidTime);
            return;
        }
        Time content_end = 0;
        for (const auto& clip : clips_)
            content_end = std::max(content_end, clip.end());
        for (const auto& spacer : spacers_)
            content_end = std::max(content_end, spacer.end());
        if (command.value.mode == TimelineEndMode::FixedEnd && command.value.end_us < content_end) {
            fail(EditErrorCode::InvalidTime);
            return;
        }
        timeline_end_ = command.value;
        if (timeline_end_.mode == TimelineEndMode::FollowContentEnd)
            timeline_end_.end_us = 0;
    }
    void execute(const AddSpacer& command) {
        Time end = 0;
        if (!mutableTrack(command.track_id) || command.start_us < 0 || command.duration_us <= 0 ||
            !addTime(command.start_us, command.duration_us, end)) {
            fail(EditErrorCode::InvalidTime, {command.track_id});
            return;
        }
        spacers_.push_back({nextId(), command.track_id, command.start_us, command.duration_us});
    }
    void execute(const MoveSpacer& command) {
        const auto found =
            std::find_if(spacers_.begin(), spacers_.end(), [&](const auto& item) { return item.id == command.id; });
        if (found == spacers_.end()) {
            fail(EditErrorCode::InvalidTarget, {command.id});
            return;
        }
        Time start = 0;
        if (!addTime(found->start_us, command.delta_us, start) || start < 0)
            fail(EditErrorCode::InvalidTime, {command.id});
        else
            found->start_us = start;
    }
    void execute(const TrimSpacer& command) {
        const auto found =
            std::find_if(spacers_.begin(), spacers_.end(), [&](const auto& item) { return item.id == command.id; });
        if (found == spacers_.end()) {
            fail(EditErrorCode::InvalidTarget, {command.id});
            return;
        }
        Time value = 0;
        if (command.edge == TrimEdge::Left) {
            const auto end = found->end();
            if (!addTime(found->start_us, command.delta_us, value) || value < 0 || value >= end)
                fail(EditErrorCode::InvalidTime, {command.id});
            else {
                found->start_us = value;
                found->duration_us = end - value;
            }
        } else if (!addTime(found->duration_us, command.delta_us, value) || value <= 0) {
            fail(EditErrorCode::InvalidTime, {command.id});
        } else {
            found->duration_us = value;
        }
    }
    void execute(const RemoveSpacer& command) {
        if (!std::erase_if(spacers_, [&](const auto& item) { return item.id == command.id; }))
            fail(EditErrorCode::InvalidTarget, {command.id});
    }
    void execute(const CloseGap& command) {
        if (!checkRange(command.span))
            return;
        for (const auto& clip : clips_)
            if (clip.start < command.span.out_us && clip.end() > command.span.in_us) {
                fail(EditErrorCode::RippleConflict, {clip.id});
                return;
            }
        for (const auto& spacer : spacers_)
            if (spacer.start_us < command.span.out_us && spacer.end() > command.span.in_us &&
                (spacer.start_us < command.span.in_us || spacer.end() > command.span.out_us)) {
                fail(EditErrorCode::RippleConflict, {spacer.id});
                return;
            }
        std::erase_if(spacers_, [&](const auto& spacer) {
            return spacer.start_us >= command.span.in_us && spacer.end() <= command.span.out_us;
        });
        for (auto& spacer : spacers_)
            spacer.start_us = mapRemoval(spacer.start_us, {command.span});
        for (auto& clip : clips_)
            clip.start = mapRemoval(clip.start, {command.span});
        for (auto& junction : transitions_) {
            junction.in_us = mapRemoval(junction.in_us, {command.span});
            junction.out_us = mapRemoval(junction.out_us, {command.span});
            junction.cut_us = mapRemoval(junction.cut_us, {command.span});
            junction.incoming_anchor_us = mapRemoval(junction.incoming_anchor_us, {command.span});
        }
        mapRange({command.span});
    }
    void execute(const AddAssetGroup& command) {
        auto_crossfade_ = command.auto_crossfade;
        const auto* source = asset(command.asset_id);
        if (!source || source->duration <= 0 || command.placement_us < 0) {
            fail(EditErrorCode::InvalidTarget, {command.asset_id});
            return;
        }
        const auto group = nextId();
        auto find_track = [&](TrackType kind, Id requested, std::set<Id>& occupied) -> Id {
            if (requested) {
                const auto* track = mutableTrack(requested);
                if (!track || track->type != kind) {
                    fail(EditErrorCode::WrongTrackKind, {requested});
                    return 0;
                }
                occupied.insert(requested);
                return requested;
            }
            for (const auto& track : tracks_)
                if (track.type == kind && !occupied.contains(track.id)) {
                    occupied.insert(track.id);
                    return track.id;
                }
            const Id id = nextId();
            tracks_.push_back({id, kind});
            occupied.insert(id);
            return id;
        };
        std::set<Id> occupied;
        if (source->source_descriptor) {
            const auto& descriptor = *source->source_descriptor;
            if (command.input_mix_selection &&
                command.input_mix_selection->asset_identity_fingerprint != descriptor.asset_identity_fingerprint) {
                fail(EditErrorCode::SourceChanged, {source->id});
                return;
            }
            std::set<engine::AudioTrackId> identities;
            std::set<uint32_t> indices;
            for (const auto& stream : descriptor.streams) {
                if (stream.ref.stream_identity == engine::AudioTrackId{} ||
                    !identities.insert(stream.ref.stream_identity).second ||
                    !indices.insert(stream.ref.container_index).second || stream.source_span.in_us < 0 ||
                    stream.source_span.out_us <= stream.source_span.in_us) {
                    fail(EditErrorCode::SourceChanged, {source->id});
                    return;
                }
                if (stream.ref.kind == engine::TimelineStreamKind::Audio &&
                    (stream.codec.channels == 0 || stream.codec.channels > 2)) {
                    fail(EditErrorCode::UnsupportedAudioLayout, {source->id});
                    return;
                }
            }
            if (command.input_mix_selection) {
                std::set<engine::AudioTrackId> selected;
                for (const auto identity : command.input_mix_selection->selected_stream_identities) {
                    const auto found =
                        std::find_if(descriptor.streams.begin(), descriptor.streams.end(), [&](const auto& stream) {
                            return stream.ref.kind == engine::TimelineStreamKind::Audio &&
                                   stream.ref.stream_identity == identity;
                        });
                    if (found == descriptor.streams.end() || !selected.insert(identity).second) {
                        fail(EditErrorCode::SourceChanged, {source->id});
                        return;
                    }
                }
            }
            size_t audio = 0;
            for (const auto& stream : descriptor.streams) {
                const bool video = stream.ref.kind == engine::TimelineStreamKind::Video;
                if (video && !command.include_video)
                    continue;
                const Id requested =
                    video ? command.video_track_id
                          : (audio < command.audio_track_ids.size() ? command.audio_track_ids[audio] : 0);
                if (!video)
                    ++audio;
                const Id track = find_track(video ? TrackType::Video : TrackType::Audio, requested, occupied);
                if (auto* destination = mutableTrack(track); destination && destination->name.empty())
                    destination->name = stream.name;
                Time start = 0;
                if (!addTime(command.placement_us, stream.timeline_offset_us, start)) {
                    fail(EditErrorCode::InvalidTime);
                    return;
                }
                Clip clip{
                    nextId(), source->id, track, group, start, stream.source_span.in_us, stream.source_span.out_us};
                clip.stream = stream.ref;
                clip.stream->asset_id = source->id;
                if (!video && command.input_mix_selection)
                    clip.enabled = std::find(command.input_mix_selection->selected_stream_identities.begin(),
                                             command.input_mix_selection->selected_stream_identities.end(),
                                             stream.ref.stream_identity) !=
                                   command.input_mix_selection->selected_stream_identities.end();
                clip.original_enabled = clip.enabled;
                if (!selection_ || video)
                    selection_ = clip.id;
                clips_.push_back(std::move(clip));
                if (video && !output_fps_.valid()) {
                    output_fps_ = stream.fps.reduced();
                    output_width_ = source->width;
                    output_height_ = source->height;
                }
            }
        } else {
            for (const auto type : {TrackType::Video, TrackType::Audio}) {
                if ((type == TrackType::Video && !command.include_video) ||
                    (type == TrackType::Audio && !source->audio))
                    continue;
                const auto requested = type == TrackType::Video
                                           ? command.video_track_id
                                           : (command.audio_track_ids.empty() ? 0 : command.audio_track_ids.front());
                const auto track = find_track(type, requested, occupied);
                const auto id = nextId();
                clips_.push_back({id, source->id, track, group, command.placement_us, 0, source->duration});
                if (type == TrackType::Video)
                    selection_ = id;
            }
            if (command.include_video && !output_fps_.valid() && source->fps_num > 0 && source->fps_den > 0) {
                output_fps_ =
                    RationalFps{static_cast<uint32_t>(source->fps_num), static_cast<uint32_t>(source->fps_den)}
                        .reduced();
                output_width_ = source->width;
                output_height_ = source->height;
            }
        }
    }
    void execute(const SetTrackEnabled& command) {
        if (auto* track = mutableTrack(command.id))
            track->edit_enabled = command.enabled;
        else
            fail(EditErrorCode::InvalidTarget, {command.id});
    }
    bool checkRange(Span span) {
        if (span.in_us < 0 || span.out_us <= span.in_us || span.out_us > duration()) {
            fail(EditErrorCode::InvalidTime);
            return false;
        }
        for (const auto& junction : transitions_) {
            const auto* incoming = clip(junction.incoming);
            const auto* outgoing = clip(junction.outgoing);
            if (!incoming || !outgoing)
                continue;
            for (const auto boundary : {span.in_us, span.out_us})
                if (incoming->start < boundary && boundary < outgoing->end()) {
                    fail(EditErrorCode::TransitionBoundaryConflict, {junction.id});
                    return false;
                }
        }
        return true;
    }
    void eraseRange(Span span, bool ripple) {
        if (!checkRange(span))
            return;
        if (ripple) {
            for (const auto& spacer : spacers_)
                if (spacer.start_us < span.out_us && spacer.end() > span.in_us) {
                    fail(EditErrorCode::RippleConflict, {spacer.id});
                    return;
                }
            for (auto& spacer : spacers_)
                spacer.start_us = mapRemoval(spacer.start_us, {span});
        }
        std::vector<Clip> result;
        std::map<Id, Id> tail_groups;
        for (const auto& clip : clips_) {
            if (clip.end() <= span.in_us || clip.start >= span.out_us) {
                result.push_back(clip);
                continue;
            }
            const bool left = clip.start < span.in_us;
            const bool right = clip.end() > span.out_us;
            if (left) {
                auto head = clip;
                head.source_out = head.source_in + span.in_us - head.start;
                head.fade_out.duration_us = std::min(head.fade_out.duration_us, head.duration());
                result.push_back(std::move(head));
            }
            if (right) {
                auto tail = clip;
                if (left) {
                    tail.id = nextId();
                    if (tail.group) {
                        auto& group = tail_groups[tail.group];
                        if (!group)
                            group = nextId();
                        tail.group = group;
                    }
                }
                tail.source_in += span.out_us - tail.start;
                tail.start = span.out_us;
                tail.fade_in.duration_us = std::min(tail.fade_in.duration_us, tail.duration());
                result.push_back(std::move(tail));
            }
        }
        std::erase_if(transitions_, [&](const auto& junction) {
            const auto* incoming = clip(junction.incoming);
            const auto* outgoing = clip(junction.outgoing);
            return !incoming || !outgoing || (span.in_us <= incoming->start && span.out_us >= outgoing->end());
        });
        clips_ = std::move(result);
        if (ripple) {
            for (auto& clip : clips_)
                clip.start = mapRemoval(clip.start, {span});
            for (auto& junction : transitions_) {
                junction.in_us = mapRemoval(junction.in_us, {span});
                junction.out_us = mapRemoval(junction.out_us, {span});
                junction.cut_us = mapRemoval(junction.cut_us, {span});
                junction.incoming_anchor_us = mapRemoval(junction.incoming_anchor_us, {span});
            }
            mapRange({span});
        }
    }
    std::optional<std::vector<Id>> scopedRange(Span& span, const std::vector<Id>& requested) {
        std::vector<Id> scope = requested;
        if (scope.empty())
            for (const auto& track : tracks_)
                scope.push_back(track.id);
        std::set<Id> unique;
        bool audio = true;
        for (const auto id : scope) {
            const auto* track = mutableTrack(id);
            if (!track || !unique.insert(id).second) {
                fail(EditErrorCode::InvalidTarget, {id});
                return std::nullopt;
            }
            audio = audio && track->type == TrackType::Audio;
        }
        if (span.in_us < 0 || span.out_us <= span.in_us || span.out_us > duration()) {
            fail(EditErrorCode::InvalidTime);
            return std::nullopt;
        }
        const auto start = boundedBoundary(span.in_us, 0, duration(), audio);
        const auto end = boundedBoundary(span.out_us, 0, duration(), audio);
        if (!start || !end || *start >= *end) {
            fail(EditErrorCode::InvalidTime);
            return std::nullopt;
        }
        span = {*start, *end};
        for (const auto& clip : clips_)
            if (contains(scope, clip.track) && clip.start < span.out_us && clip.end() > span.in_us && clip.group)
                for (const auto& member : clips_)
                    if (member.group == clip.group && !contains(scope, member.track)) {
                        fail(EditErrorCode::LinkedScopeRequired, {clip.id, member.id});
                        return std::nullopt;
                    }
        return scope;
    }
    void splitScopedRange(Span span, const std::vector<Id>& scope) {
        const bool audio = std::none_of(tracks_.begin(), tracks_.end(), [&](const auto& track) {
            return contains(scope, track.id) && track.type == TrackType::Video;
        });
        for (const auto boundary : {span.in_us, span.out_us}) {
            std::vector<Id> ids;
            for (const auto& clip : clips_)
                if (contains(scope, clip.track) && clip.start < boundary && boundary < clip.end())
                    ids.push_back(clip.id);
            if (!ids.empty())
                splitAt({ids, boundary, true}, audio);
            if (last_error_)
                return;
        }
    }
    void execute(const SplitRange& command) {
        auto span = command.span;
        const auto scope = scopedRange(span, command.track_ids);
        if (scope)
            splitScopedRange(span, *scope);
    }
    void execute(const LiftRange& command) {
        if (command.track_ids.empty()) {
            eraseRange(command.span, false);
            return;
        }
        auto span = command.span;
        const auto scope = scopedRange(span, command.track_ids);
        if (!scope)
            return;
        const auto old_duration = duration();
        splitScopedRange(span, *scope);
        if (last_error_)
            return;
        std::vector<Id> inside;
        for (const auto& clip : clips_)
            if (contains(*scope, clip.track) && clip.start >= span.in_us && clip.end() <= span.out_us)
                inside.push_back(clip.id);
        if (inside.empty())
            return;
        removeTargets(inside, false, false);
        if (duration() < old_duration)
            timeline_end_ = {TimelineEndMode::FixedEnd, old_duration};
    }
    void execute(const RippleRemoveRange& command) {
        if (command.track_ids.empty()) {
            eraseRange(command.span, true);
            return;
        }
        auto span = command.span;
        const auto scope = scopedRange(span, command.track_ids);
        if (!scope)
            return;
        for (const auto& clip : clips_)
            if (!contains(*scope, clip.track) && clip.end() > span.in_us) {
                fail(EditErrorCode::RippleConflict, {clip.id});
                return;
            }
        for (const auto& spacer : spacers_)
            if (!contains(*scope, spacer.track) && spacer.end() > span.in_us) {
                fail(EditErrorCode::RippleConflict, {spacer.id});
                return;
            }
        splitScopedRange(span, *scope);
        if (!last_error_) {
            eraseRange(span, true);
            if (!last_error_ && timeline_end_.mode == TimelineEndMode::FixedEnd)
                timeline_end_.end_us = mapRemoval(timeline_end_.end_us, {span});
        }
    }
    void execute(const AdjustRangeGain& command) {
        auto span = command.span;
        const auto scope = scopedRange(span, command.track_ids);
        if (!scope)
            return;
        if (!std::isfinite(command.delta_db) || !std::isfinite(command.delta_db * 10) ||
            std::abs(command.delta_db * 10 - std::round(command.delta_db * 10)) > 0.0000001) {
            fail(EditErrorCode::NonfiniteValue);
            return;
        }
        if (command.delta_db == 0)
            return;
        const auto first = engine::AudioSampleIndex(span.in_us);
        const auto last = engine::AudioSampleIndex(span.out_us);
        const auto ramp = std::min<int64_t>(3840, (last - first) / 4);
        for (auto& clip : clips_) {
            if (!contains(*scope, clip.track) || clip.start >= span.out_us || clip.end() <= span.in_us)
                continue;
            const auto* track = mutableTrack(clip.track);
            if (trackLocked(clip.track)) {
                fail(EditErrorCode::TrackLocked, {clip.track});
                return;
            }
            if (!track || track->type != TrackType::Audio)
                continue;
            const auto offset = engine::AudioSampleIndex(clip.source_in - clip.start);
            clip.gain_envelope.ranges.push_back({first + offset, last + offset, ramp, command.delta_db});
        }
    }
    void execute(const KeepRange& command) {
        if (!checkRange(command.span))
            return;
        std::vector<Spacer> retained_spacers;
        for (auto spacer : spacers_) {
            const auto begin = std::max(spacer.start_us, command.span.in_us);
            const auto end = std::min(spacer.end(), command.span.out_us);
            if (begin < end) {
                spacer.start_us = begin - command.span.in_us;
                spacer.duration_us = end - begin;
                retained_spacers.push_back(spacer);
            }
        }
        spacers_ = std::move(retained_spacers);
        std::vector<Clip> result;
        for (const auto& clip : clips_) {
            const auto begin = std::max(clip.start, command.span.in_us);
            const auto end = std::min(clip.end(), command.span.out_us);
            if (begin >= end)
                continue;
            auto retained = clip;
            retained.source_in += begin - clip.start;
            retained.source_out = retained.source_in + end - begin;
            retained.start = begin - command.span.in_us;
            retained.fade_in.duration_us = std::min(retained.fade_in.duration_us, retained.duration());
            retained.fade_out.duration_us = std::min(retained.fade_out.duration_us, retained.duration());
            result.push_back(std::move(retained));
        }
        std::erase_if(transitions_, [&](const auto& junction) {
            const auto* incoming = clip(junction.incoming);
            const auto* outgoing = clip(junction.outgoing);
            return !incoming || !outgoing || incoming->start < command.span.in_us ||
                   outgoing->end() > command.span.out_us;
        });
        for (auto& junction : transitions_) {
            junction.incoming_anchor_us -= command.span.in_us;
            junction.in_us -= command.span.in_us;
            junction.out_us -= command.span.in_us;
            junction.cut_us = std::clamp(junction.cut_us, command.span.in_us, command.span.out_us) - command.span.in_us;
        }
        clips_ = std::move(result);
        result_range_.in_us =
            std::clamp(result_range_.in_us, command.span.in_us, command.span.out_us) - command.span.in_us;
        if (result_range_.out_mode == ResultOutMode::Fixed)
            result_range_.out_us =
                std::clamp(result_range_.out_us, command.span.in_us, command.span.out_us) - command.span.in_us;
    }
    void execute(const Trim& input) {
        auto command = input;
        auto_crossfade_ = command.auto_crossfade;
        auto requested = command.targets;
        if (requested.empty())
            requested.push_back(command.lead_id);
        const auto ids = targets(requested, command.expand_linked);
        const auto* lead = clip(command.lead_id);
        if (last_error_ || !lead || !contains(ids, command.lead_id)) {
            fail(EditErrorCode::InvalidTarget, {command.lead_id});
            return;
        }
        if (command.delta_us == 0)
            return;
        const auto edge = command.edge == TrimEdge::Left ? lead->start : lead->end();
        Time requested_edge = 0;
        if (!addTime(edge, command.delta_us, requested_edge)) {
            fail(EditErrorCode::InvalidTime, ids);
            return;
        }
        if (requested_edge >= 0)
            command.delta_us = quantizeBoundary(requested_edge, audioOperation(ids)) - edge;
        const bool audio = audioOperation(ids);
        Time lower = (std::numeric_limits<Time>::min)();
        Time upper = (std::numeric_limits<Time>::max)();
        Time suffix = 0;
        for (const auto id : ids) {
            const auto* clip = this->clip(id);
            const auto* source = asset(clip->asset);
            Time source_begin = 0;
            Time source_end = source->duration;
            if (clip->stream && source->source_descriptor)
                for (const auto& stream : source->source_descriptor->streams)
                    if (stream.ref.stream_identity == clip->stream->stream_identity) {
                        source_begin = stream.source_span.in_us;
                        source_end = stream.source_span.out_us;
                    }
            Time minimum = 1;
            const auto fixed = command.edge == TrimEdge::Left ? clip->end() : clip->start;
            const auto index = gridIndex(fixed, audio);
            if (index) {
                const auto interval = command.edge == TrimEdge::Left && *index > 0 ? *index - 1 : *index;
                const auto from = gridBoundary(interval, audio);
                const auto to =
                    interval == (std::numeric_limits<Time>::max)() ? std::nullopt : gridBoundary(interval + 1, audio);
                if (!from || !to) {
                    fail(EditErrorCode::InvalidTime, {id});
                    return;
                }
                minimum = *to - *from;
            }
            if (command.edge == TrimEdge::Left) {
                lower = std::max(lower, source_begin - clip->source_in);
                if (command.mode == TrimMode::Fixed)
                    lower = std::max(lower, -clip->start);
                upper = std::min(upper, clip->duration() - minimum);
            } else {
                lower = std::max(lower, minimum - clip->duration());
                upper = std::min(upper, source_end - clip->source_out);
            }
            suffix = std::max(suffix, clip->end());
        }
        if (lower > upper) {
            fail(EditErrorCode::SourceBounds, ids);
            return;
        }
        if (!command.clamp_to_bounds && (command.delta_us < lower || command.delta_us > upper)) {
            fail(EditErrorCode::SourceBounds, ids);
            return;
        }
        Time delta = std::clamp(command.delta_us, lower, upper);
        if (audio || output_fps_.valid()) {
            Time minimum_edge = 0;
            Time maximum_edge = 0;
            Time desired_edge = 0;
            if (!addTime(edge, lower, minimum_edge) || !addTime(edge, upper, maximum_edge) ||
                !addTime(edge, delta, desired_edge)) {
                fail(EditErrorCode::InvalidTime, ids);
                return;
            }
            const auto boundary = boundedBoundary(desired_edge, std::max(Time{0}, minimum_edge), maximum_edge, audio);
            if (!boundary) {
                fail(EditErrorCode::SourceBounds, ids);
                return;
            }
            delta = *boundary - edge;
        }
        if (delta == 0)
            return;
        if (!command.expand_linked)
            detachPartialGroups(ids);
        const Time shift = command.edge == TrimEdge::Left ? -delta : delta;
        if (command.mode == TrimMode::Ripple && !checkLinkedSuffix(suffix, ids))
            return;
        if (command.mode == TrimMode::Ripple)
            for (auto& spacer : spacers_) {
                if (spacer.start_us < suffix && spacer.end() > suffix) {
                    fail(EditErrorCode::RippleConflict, {spacer.id});
                    return;
                }
                if (spacer.start_us >= suffix &&
                    (!addTime(spacer.start_us, shift, spacer.start_us) || spacer.start_us < 0)) {
                    fail(EditErrorCode::InvalidTime, {spacer.id});
                    return;
                }
            }
        if (command.mode == TrimMode::Ripple)
            for (const auto& clip : clips_)
                if (!contains(ids, clip.id) && clip.start < suffix && clip.end() > suffix) {
                    fail(EditErrorCode::RippleConflict, {clip.id});
                    return;
                }
        for (auto& clip : clips_) {
            if (contains(ids, clip.id)) {
                if (command.edge == TrimEdge::Left) {
                    clip.source_in += delta;
                    if (command.mode == TrimMode::Fixed)
                        clip.start += delta;
                } else {
                    clip.source_out += delta;
                }
                if (!fitFades(clip, command.edge == TrimEdge::Left ? FadeEdge::In : FadeEdge::Out))
                    return;
            } else if (command.mode == TrimMode::Ripple && clip.start >= suffix) {
                if (!addTime(clip.start, shift, clip.start)) {
                    fail(EditErrorCode::InvalidTime, {clip.id});
                    return;
                }
            }
        }
        if (command.mode == TrimMode::Ripple) {
            if (shift < 0) {
                mapRange({{suffix + shift, suffix}});
            } else {
                if (result_range_.in_us >= suffix && !addTime(result_range_.in_us, shift, result_range_.in_us))
                    fail(EditErrorCode::InvalidTime);
                if (result_range_.out_mode == ResultOutMode::Fixed && result_range_.out_us >= suffix &&
                    !addTime(result_range_.out_us, shift, result_range_.out_us))
                    fail(EditErrorCode::InvalidTime);
            }
        }
    }
    void execute(const SetClipEnabled& command) {
        if (auto* clip = mutableClip(command.id))
            clip->enabled = command.enabled;
        else
            fail(EditErrorCode::InvalidTarget, {command.id});
    }
    void execute(const PasteClips& command) {
        if (!command.clipboard || command.clipboard->clips.empty() || command.at_us < 0) {
            fail(EditErrorCode::InvalidTarget);
            return;
        }
        const auto& copied = *command.clipboard;
        for (const auto& expected : copied.assets) {
            const auto* current = expected ? asset(expected->id) : nullptr;
            if (!current || current->state != AssetState::Available) {
                fail(EditErrorCode::MissingSource, expected ? std::vector<Id>{expected->id} : std::vector<Id>{});
                return;
            }
            if (current->source_version != expected->source_version || current->path != expected->path ||
                current->duration != expected->duration ||
                bool(current->source_descriptor) != bool(expected->source_descriptor)) {
                fail(EditErrorCode::SourceChanged, {expected->id});
                return;
            }
            if (expected->source_descriptor) {
                const auto& identity = expected->source_descriptor->asset_identity_fingerprint;
                const bool known = std::any_of(identity.begin(), identity.end(), [](auto byte) { return byte != 0; });
                if (current->source_descriptor->file_identity != expected->source_descriptor->file_identity ||
                    (known && current->source_descriptor->asset_identity_fingerprint != identity)) {
                    fail(EditErrorCode::SourceChanged, {expected->id});
                    return;
                }
            }
        }
        const auto copied_track = [&](Id id) -> const Track* {
            const auto found = std::find_if(copied.tracks.begin(), copied.tracks.end(),
                                            [id](const auto& track) { return track.id == id; });
            return found == copied.tracks.end() ? nullptr : &*found;
        };
        bool audio = true;
        std::set<Id> used_tracks;
        for (const auto& clip : copied.clips) {
            const auto* track = copied_track(clip.track);
            if (!track || std::none_of(copied.assets.begin(), copied.assets.end(),
                                       [&](const auto& source) { return source && source->id == clip.asset; })) {
                fail(EditErrorCode::InvalidTarget, {clip.id});
                return;
            }
            audio = audio && track->type == TrackType::Audio;
            used_tracks.insert(clip.track);
        }
        const auto at = quantizeBoundary(command.at_us, audio);
        const auto* leading_track = copied_track(copied.clips.front().track);
        const auto* active = command.active_track ? mutableTrack(command.active_track) : nullptr;
        if (command.active_track &&
            (!active || std::none_of(copied.clips.begin(), copied.clips.end(), [&](const auto& clip) {
                const auto* track = copied_track(clip.track);
                return clip.start == 0 && track && track->type == active->type;
            }))) {
            fail(EditErrorCode::WrongTrackKind, {command.active_track});
            return;
        }
        const auto active_id = active ? active->id : Id{0};
        const auto active_kind = active ? active->type : leading_track->type;
        std::map<Id, Id> destination_tracks;
        if (command.keep_tracks)
            for (const auto id : used_tracks) {
                const auto* track = mutableTrack(id);
                if (!track || track->type != copied_track(id)->type) {
                    fail(EditErrorCode::InvalidTarget, {id});
                    return;
                }
                destination_tracks[id] = id;
            }
        for (const auto kind : {TrackType::Video, TrackType::Audio}) {
            if (command.keep_tracks)
                break;
            std::vector<Id> original;
            std::vector<Id> destination;
            for (const auto& track : copied.tracks)
                if (track.type == kind)
                    original.push_back(track.id);
            for (const auto& track : tracks_)
                if (track.type == kind)
                    destination.push_back(track.id);
            const auto first =
                std::find_if(original.begin(), original.end(), [&](Id id) { return used_tracks.contains(id); });
            if (first == original.end())
                continue;
            const auto anchor = active_id && active_kind == kind ? active_id
                                : (!command.active_track && leading_track->type == kind && !destination.empty())
                                    ? destination.front()
                                    : Id{0};
            const auto destination_anchor =
                anchor ? std::find(destination.begin(), destination.end(), anchor) : destination.begin();
            const auto base = static_cast<size_t>(destination_anchor - destination.begin());
            for (auto source = first; source != original.end(); ++source) {
                if (!used_tracks.contains(*source))
                    continue;
                const auto index = base + static_cast<size_t>(source - first);
                while (destination.size() <= index) {
                    Track created{nextId(), kind};
                    if (!created.id)
                        return;
                    destination.push_back(created.id);
                    const auto row =
                        kind == TrackType::Video
                            ? std::find_if(tracks_.begin(), tracks_.end(),
                                           [](const auto& track) { return track.type == TrackType::Audio; })
                            : tracks_.end();
                    tracks_.insert(row, std::move(created));
                }
                destination_tracks[*source] = destination[index];
            }
        }
        if (command.insert) {
            if (copied.duration_us <= 0) {
                fail(EditErrorCode::InvalidTime);
                return;
            }
            if (!checkLinkedSuffix(at))
                return;
            for (const auto& clip : clips_) {
                const bool shifted = clip.start >= at;
                if (shifted) {
                    const auto* track = mutableTrack(clip.track);
                    Time shifted_start = 0, shifted_end = 0;
                    if (!track || !addTime(clip.start, copied.duration_us, shifted_start) ||
                        !addTime(clip.end(), copied.duration_us, shifted_end) ||
                        quantizeBoundary(shifted_start, track->type == TrackType::Audio) != shifted_start ||
                        quantizeBoundary(shifted_end, track->type == TrackType::Audio) != shifted_end) {
                        fail(EditErrorCode::InvalidTime, {clip.id});
                        return;
                    }
                }
            }
            for (auto& clip : clips_) {
                if (clip.start < at && clip.end() > at) {
                    fail(EditErrorCode::RippleConflict, {clip.id});
                    return;
                }
                if (clip.start >= at && !addTime(clip.start, copied.duration_us, clip.start)) {
                    fail(EditErrorCode::InvalidTime, {clip.id});
                    return;
                }
            }
            for (auto& spacer : spacers_) {
                if (spacer.start_us < at && spacer.end() > at) {
                    fail(EditErrorCode::RippleConflict, {spacer.id});
                    return;
                }
                if (spacer.start_us >= at && !addTime(spacer.start_us, copied.duration_us, spacer.start_us)) {
                    fail(EditErrorCode::InvalidTime, {spacer.id});
                    return;
                }
            }
            for (auto& junction : transitions_)
                for (auto* time : {&junction.in_us, &junction.out_us, &junction.cut_us, &junction.incoming_anchor_us})
                    if (*time >= at && !addTime(*time, copied.duration_us, *time)) {
                        fail(EditErrorCode::InvalidTime, {junction.id});
                        return;
                    }
            if (result_range_.in_us > at && !addTime(result_range_.in_us, copied.duration_us, result_range_.in_us)) {
                fail(EditErrorCode::InvalidTime);
                return;
            }
            if (result_range_.out_mode == ResultOutMode::Fixed && result_range_.out_us >= at &&
                !addTime(result_range_.out_us, copied.duration_us, result_range_.out_us)) {
                fail(EditErrorCode::InvalidTime);
                return;
            }
            if (timeline_end_.mode == TimelineEndMode::FixedEnd && timeline_end_.end_us >= at &&
                !addTime(timeline_end_.end_us, copied.duration_us, timeline_end_.end_us)) {
                fail(EditErrorCode::InvalidTime);
                return;
            }
        }
        auto_crossfade_ = command.auto_crossfade;
        std::map<Id, Id> clips;
        std::map<Id, Id> groups;
        for (auto clip : copied.clips) {
            const auto original = clip.id;
            if (clips.contains(original) || !addTime(at, clip.start, clip.start) || clip.start < 0) {
                fail(EditErrorCode::InvalidTime, {original});
                return;
            }
            clip.id = nextId();
            if (!clip.id)
                return;
            clips[original] = clip.id;
            if (clip.group) {
                auto& group = groups[clip.group];
                if (!group)
                    group = nextId();
                if (!group)
                    return;
                clip.group = group;
            }
            clip.track = destination_tracks.at(clip.track);
            selection_ = clip.id;
            clips_.push_back(std::move(clip));
        }
        for (auto junction : copied.junctions) {
            if (!clips.contains(junction.outgoing) || !clips.contains(junction.incoming)) {
                fail(EditErrorCode::InvalidTarget, {junction.id});
                return;
            }
            junction.outgoing = clips.at(junction.outgoing);
            junction.incoming = clips.at(junction.incoming);
            junction.track = destination_tracks.at(junction.track);
            junction.id = nextId();
            if (!junction.id)
                return;
            for (auto* time : {&junction.in_us, &junction.out_us, &junction.cut_us, &junction.incoming_anchor_us})
                if (!addTime(*time, at, *time)) {
                    fail(EditErrorCode::InvalidTime, {junction.id});
                    return;
                }
            transitions_.push_back(std::move(junction));
        }
    }
    void execute(const RenameTrack& command) {
        auto* track = mutableTrack(command.id);
        if (!track || command.name.empty())
            fail(EditErrorCode::InvalidTarget, {command.id});
        else
            track->name = command.name;
    }
    void execute(const SetGainKey& command) {
        auto* clip = mutableClip(command.id);
        const auto* track = clip ? mutableTrack(clip->track) : nullptr;
        if (!clip || !track || track->type != TrackType::Audio || command.source_us < clip->source_in ||
            command.source_us >= clip->source_out || !std::isfinite(command.value)) {
            fail(EditErrorCode::InvalidTarget, {command.id});
            return;
        }
        auto& channel = clip->gain_envelope.channel;
        const auto time = engine::AudioSampleTime(engine::AudioSampleIndex(command.source_us));
        if (time < clip->source_in || time >= clip->source_out) {
            fail(EditErrorCode::InvalidTime, {command.id});
            return;
        }
        if (command.original_source_us) {
            const auto key = std::find_if(channel.keys.begin(), channel.keys.end(), [&](const auto& item) {
                return item.source_us == *command.original_source_us;
            });
            if (key == channel.keys.end() || (time != *command.original_source_us &&
                                              std::any_of(channel.keys.begin(), channel.keys.end(),
                                                          [&](const auto& item) { return item.source_us == time; }))) {
                fail(EditErrorCode::InvalidTarget, {command.id});
                return;
            }
            if (command.remove) {
                channel.keys.erase(key);
                return;
            }
            const auto interpolation = key->interpolation;
            channel.keys.erase(key);
            engine::PutKey(channel, time, command.value, interpolation);
        } else {
            if (command.remove) {
                fail(EditErrorCode::InvalidTarget, {command.id});
                return;
            }
            if (channel.keys.empty()) {
                engine::PutKey(channel, engine::AudioSampleTime(engine::AudioSampleIndex(clip->source_in)), 0);
                engine::PutKey(channel, engine::AudioSampleTime(engine::AudioSampleIndex(clip->source_out)), 0);
            }
            engine::PutKey(channel, time, command.value);
        }
    }
    void execute(const SetGain& command) {
        if (!std::isfinite(command.gain_db) || command.gain_db < -60 ||
            command.gain_db > (command.target == GainTarget::Track ? 12 : 24) ||
            std::abs(command.gain_db * 10 - std::round(command.gain_db * 10)) > 0.0000001) {
            fail(EditErrorCode::NonfiniteValue, {command.id});
            return;
        }
        if (command.target == GainTarget::Track) {
            if (!command.targets.empty()) {
                fail(EditErrorCode::InvalidTarget, command.targets);
                return;
            }
            auto* track = mutableTrack(command.id);
            if (!track || track->type != TrackType::Audio)
                fail(EditErrorCode::WrongTrackKind, {command.id});
            else if (trackLocked(track->id))
                fail(EditErrorCode::TrackLocked, {track->id});
            else
                track->gain_db = command.gain_db;
        } else {
            if (!command.targets.empty() && command.id) {
                fail(EditErrorCode::InvalidTarget, command.targets);
                return;
            }
            const auto requested = command.targets.empty() ? std::vector<Id>{command.id} : command.targets;
            std::set<Id> seen;
            std::vector<Clip*> clips;
            clips.reserve(requested.size());
            for (const auto id : requested) {
                auto* clip = mutableClip(id);
                const auto* track = clip ? mutableTrack(clip->track) : nullptr;
                if (!id || !seen.insert(id).second || !clip) {
                    fail(EditErrorCode::InvalidTarget, {id});
                    return;
                }
                if (!track || track->type != TrackType::Audio) {
                    fail(EditErrorCode::WrongTrackKind, {id});
                    return;
                }
                if (trackLocked(track->id)) {
                    fail(EditErrorCode::TrackLocked, {track->id});
                    return;
                }
                clips.push_back(clip);
            }
            for (auto* clip : clips)
                clip->gain_db = command.gain_db;
        }
    }
    void execute(const SetVideoKey& command) {
        auto* clip = mutableClip(command.id);
        const auto* track = clip ? mutableTrack(clip->track) : nullptr;
        if (!clip || !track || track->type != TrackType::Video || command.property < 0 || command.property > 4 ||
            command.timeline_us < clip->start || command.timeline_us >= clip->end()) {
            fail(EditErrorCode::InvalidTarget, {command.id});
            return;
        }
        std::array<double*, 5> constants{&clip->transform.x, &clip->transform.y, &clip->transform.scale,
                                         &clip->transform.rotation, &clip->opacity};
        auto& channel = command.property == 4 ? clip->opacity_channel : clip->transform_channels[command.property];
        const auto time = clip->source_in + (command.timeline_us - clip->start);
        const auto value = engine::EvaluateChannel(channel, *constants[command.property], time);
        const auto key = std::find_if(channel.keys.begin(), channel.keys.end(),
                                      [&](const auto& item) { return item.source_us == time; });
        if (command.value) {
            if (key == channel.keys.end()) {
                fail(EditErrorCode::InvalidTarget, {command.id});
                return;
            }
            key->value = *command.value;
        } else if (command.interpolation) {
            if (key == channel.keys.end()) {
                fail(EditErrorCode::InvalidTarget, {command.id});
                return;
            }
            key->interpolation = *command.interpolation;
        } else if (key == channel.keys.end()) {
            engine::PutKey(channel, time, value);
        } else {
            channel.keys.erase(key);
            if (channel.keys.empty())
                *constants[command.property] = value;
        }
    }
    void execute(const SetVideoTransform& command) {
        auto* clip = mutableClip(command.id);
        const auto* track = clip ? mutableTrack(clip->track) : nullptr;
        if (!clip || !track || track->type != TrackType::Video || command.timeline_us < clip->start ||
            command.timeline_us >= clip->end()) {
            fail(EditErrorCode::InvalidTarget, {command.id});
            return;
        }
        const auto time = clip->source_in + (command.timeline_us - clip->start);
        std::array<double*, 4> constants{&clip->transform.x, &clip->transform.y, &clip->transform.scale,
                                         &clip->transform.rotation};
        const std::array<double, 4> values{command.value.x, command.value.y, command.value.scale,
                                           command.value.rotation};
        for (size_t i = 0; i < constants.size(); ++i)
            engine::EditChannel(clip->transform_channels[i], *constants[i], clip->source_in, time, values[i],
                                command.auto_key, i == 2,
                                i < 2 ? engine::KeyInterpolation::Smooth : engine::KeyInterpolation::Linear);
    }
    void execute(const SetClipOpacity& command) {
        auto* clip = mutableClip(command.id);
        const auto* track = clip ? mutableTrack(clip->track) : nullptr;
        if (!std::isfinite(command.opacity) || command.opacity < 0 || command.opacity > 1)
            fail(EditErrorCode::NonfiniteValue, {command.id});
        else if (!clip || !track || track->type != TrackType::Video)
            fail(EditErrorCode::WrongTrackKind, {command.id});
        else if (command.timeline_us < clip->start || command.timeline_us >= clip->end())
            fail(EditErrorCode::InvalidTarget, {command.id});
        else {
            const auto time = clip->source_in + (command.timeline_us - clip->start);
            engine::EditChannel(clip->opacity_channel, clip->opacity, clip->source_in, time, command.opacity,
                                command.auto_key);
        }
    }
    void execute(const CreateTrack& command) {
        Track track{nextId(), command.kind, command.name};
        tracks_.insert(tracks_.begin() + std::min(command.index, tracks_.size()), std::move(track));
    }
    void execute(const ReorderTrack& command) {
        auto* track = mutableTrack(command.track_id);
        if (!track) {
            fail(EditErrorCode::InvalidTarget, {command.track_id});
            return;
        }
        const auto previous = static_cast<size_t>(track - tracks_.data());
        const auto target = std::min(command.index, tracks_.size() - 1);
        for (size_t index = std::min(previous, target); index <= std::max(previous, target); ++index)
            if (tracks_[index].type != track->type) {
                fail(EditErrorCode::WrongTrackKind, {command.track_id});
                return;
            }
        auto copy = *track;
        std::erase_if(tracks_, [&](const auto& item) { return item.id == command.track_id; });
        tracks_.insert(tracks_.begin() + std::min(command.index, tracks_.size()), std::move(copy));
    }
    void execute(const DeleteTrack& command) {
        const auto* track = mutableTrack(command.track_id);
        if (!track) {
            fail(EditErrorCode::InvalidTarget, {command.track_id});
            return;
        }
        std::vector<Id> removed;
        for (const auto& clip : clips_)
            if (clip.track == command.track_id)
                removed.push_back(clip.id);
        const bool has_spacers = std::any_of(spacers_.begin(), spacers_.end(),
                                             [&](const auto& item) { return item.track == command.track_id; });
        if ((!removed.empty() || has_spacers) && command.confirmed_contents_revision != revision_) {
            fail(EditErrorCode::StaleRevision, {command.track_id});
            return;
        }
        removeTargets(removed, false, false);
        std::erase_if(spacers_, [&](const auto& item) { return item.track == command.track_id; });
        std::erase_if(tracks_, [&](const auto& item) { return item.id == command.track_id; });
        if (std::none_of(tracks_.begin(), tracks_.end(),
                         [](const auto& item) { return item.type == TrackType::Video; }))
            tracks_.insert(tracks_.begin(), {nextId(), TrackType::Video});
    }
    void execute(const Unlink& command) {
        const auto ids = targets(command.targets, false);
        for (auto& clip : clips_)
            if (contains(ids, clip.id))
                clip.group = 0;
    }
    void execute(const Relink& command) {
        const auto ids = targets(command.targets, false);
        if (last_error_ || ids.size() < 2)
            return;
        const auto group = nextId();
        for (auto& clip : clips_)
            if (contains(ids, clip.id))
                clip.group = group;
    }
    void execute(const ReplaceAssetSource& command) {
        const auto found = std::find_if(assets_.begin(), assets_.end(),
                                        [&](const auto& value) { return value.id == command.asset_id; });
        if (found == assets_.end() || found->source_version != command.expected_source_version ||
            command.replacement.id != command.asset_id || command.replacement.path.empty() ||
            command.replacement.duration <= 0 || command.replacement.state != AssetState::Available ||
            !command.replacement.source_descriptor || !command.replacement.source_version ||
            command.replacement.source_version <= source_version_high_watermark_) {
            fail(EditErrorCode::SourceChanged, {command.asset_id});
            return;
        }
        const Asset previous = *found;
        auto replacement = command.replacement;
        const auto& streams = replacement.source_descriptor->streams;
        const auto& fingerprint = replacement.source_descriptor->asset_identity_fingerprint;
        if (std::none_of(fingerprint.begin(), fingerprint.end(), [](auto byte) { return byte != 0; }) ||
            (!command.adopt_changed_bytes &&
             (!previous.source_descriptor || previous.source_descriptor->asset_identity_fingerprint != fingerprint))) {
            fail(EditErrorCode::SourceChanged, {command.asset_id});
            return;
        }
        std::set<uint32_t> indices;
        std::set<engine::AudioTrackId> identities;
        for (const auto& stream : streams) {
            if (!indices.insert(stream.ref.container_index).second ||
                stream.ref.stream_identity == engine::AudioTrackId{} ||
                !identities.insert(stream.ref.stream_identity).second || stream.source_span.in_us < 0 ||
                stream.source_span.out_us <= stream.source_span.in_us ||
                stream.source_span.out_us > replacement.duration ||
                (stream.ref.kind == engine::TimelineStreamKind::Audio &&
                 (stream.codec.channels == 0 || stream.codec.channels > 2 || stream.codec.sample_rate == 0))) {
                fail(EditErrorCode::SourceChanged, {command.asset_id});
                return;
            }
        }
        const auto by_position = [&](const StreamRef& reference) -> const SourceStreamDescriptor* {
            const auto stream = std::find_if(streams.begin(), streams.end(), [&](const auto& item) {
                return item.ref.kind == reference.kind && item.ref.container_index == reference.container_index;
            });
            return stream == streams.end() ? nullptr : &*stream;
        };
        if (previous.source_descriptor) {
            if (previous.source_descriptor->streams.size() != streams.size()) {
                fail(EditErrorCode::SourceChanged, {command.asset_id});
                return;
            }
            for (const auto& old : previous.source_descriptor->streams) {
                const auto* next = by_position(old.ref);
                if (!next || next->timeline_offset_us != old.timeline_offset_us ||
                    (old.ref.kind == engine::TimelineStreamKind::Audio &&
                     (next->codec.channels != old.codec.channels ||
                      next->codec.channel_layout != old.codec.channel_layout)) ||
                    (old.ref.kind == engine::TimelineStreamKind::Video && next->fps != old.fps)) {
                    fail(EditErrorCode::SourceChanged, {command.asset_id});
                    return;
                }
            }
        }
        for (auto& clip : clips_) {
            if (clip.asset != command.asset_id)
                continue;
            if (trackLocked(clip.track)) {
                fail(EditErrorCode::TrackLocked, {clip.track});
                return;
            }
            const SourceStreamDescriptor* next = clip.stream ? by_position(*clip.stream) : nullptr;
            if (!clip.stream) {
                const auto* track = mutableTrack(clip.track);
                const auto kind = track && track->type == TrackType::Audio ? engine::TimelineStreamKind::Audio
                                                                           : engine::TimelineStreamKind::Video;
                for (const auto& stream : streams)
                    if (stream.ref.kind == kind) {
                        if (next) {
                            fail(EditErrorCode::SourceChanged, {clip.id});
                            return;
                        }
                        next = &stream;
                    }
            }
            if (!next || clip.source_in < next->source_span.in_us || clip.source_out > next->source_span.out_us ||
                clip.source_out > replacement.duration) {
                fail(EditErrorCode::SourceBounds, {clip.id});
                return;
            }
            clip.stream = next->ref;
            clip.stream->asset_id = command.asset_id;
        }
        const auto remap_identity = [&](engine::AudioTrackId identity) -> std::optional<engine::AudioTrackId> {
            if (!previous.source_descriptor)
                return std::nullopt;
            for (const auto& old : previous.source_descriptor->streams)
                if (old.ref.kind == engine::TimelineStreamKind::Audio && old.ref.stream_identity == identity)
                    if (const auto* next = by_position(old.ref))
                        return next->ref.stream_identity;
            return std::nullopt;
        };
        if (!command.adopt_changed_bytes && previous.input_mix_selection) {
            replacement.input_mix_selection = previous.input_mix_selection;
            replacement.input_mix_selection->asset_identity_fingerprint = fingerprint;
            for (auto& identity : replacement.input_mix_selection->selected_stream_identities) {
                const auto mapped = remap_identity(identity);
                if (!mapped) {
                    fail(EditErrorCode::SourceChanged, {command.asset_id});
                    return;
                }
                identity = *mapped;
            }

            replacement.mix_decision_required = previous.mix_decision_required;
        }
        if (command.adopt_changed_bytes && replacement.mix_decision_required) {
            fail(EditErrorCode::MixSelectionRequired, {command.asset_id});
            return;
        }
        if (replacement.input_mix_selection) {
            if (replacement.input_mix_selection->asset_identity_fingerprint != fingerprint) {
                fail(EditErrorCode::SourceChanged, {command.asset_id});
                return;
            }
            std::set<engine::AudioTrackId> selected;
            for (const auto identity : replacement.input_mix_selection->selected_stream_identities)
                if (!selected.insert(identity).second ||
                    std::none_of(streams.begin(), streams.end(), [&](const auto& stream) {
                        return stream.ref.kind == engine::TimelineStreamKind::Audio &&
                               stream.ref.stream_identity == identity;
                    })) {
                    fail(EditErrorCode::SourceChanged, {command.asset_id});
                    return;
                }
            if (command.adopt_changed_bytes) {
                replacement.input_mix_selection->authority = InputMixAuthority::UserConfirmed;
                replacement.input_mix_selection->provenance_fingerprint = {};
                for (auto& clip : clips_)
                    if (clip.asset == command.asset_id && clip.stream &&
                        clip.stream->kind == engine::TimelineStreamKind::Audio) {
                        const bool audible = selected.contains(clip.stream->stream_identity);
                        if (clip.enabled == clip.original_enabled)
                            clip.enabled = audible;
                        clip.original_enabled = audible;
                    }
            }
        } else if (command.adopt_changed_bytes && std::any_of(streams.begin(), streams.end(), [](const auto& stream) {
                       return stream.ref.kind == engine::TimelineStreamKind::Audio;
                   })) {
            fail(EditErrorCode::MixSelectionRequired, {command.asset_id});
            return;
        }
        replacement.original_recipe = previous.original_recipe;
        if (replacement.original_recipe) {
            if (replacement.original_recipe->source_span.out_us > replacement.duration) {
                fail(EditErrorCode::SourceBounds, {command.asset_id});
                return;
            }
            for (auto& reference : replacement.original_recipe->streams) {
                const auto* next = by_position(reference);
                if (!next) {
                    fail(EditErrorCode::SourceChanged, {command.asset_id});
                    return;
                }
                reference = next->ref;
                reference.asset_id = command.asset_id;
            }
        }
        replacement.markers = previous.markers;
        *found = std::move(replacement);
        source_binding_changes_.push_back(command.asset_id);
        source_version_high_watermark_ = found->source_version;
    }
    void execute(const SetFade& input) {
        auto command = input;
        auto* clip = mutableClip(command.clip_id);
        if (!clip) {
            fail(EditErrorCode::InvalidTarget, {command.clip_id});
            return;
        }
        if (command.fade.duration_us < 0 || !engine::EvaluateCurve(command.fade.curve, 0)) {
            fail(EditErrorCode::InvalidCurve, {command.clip_id});
            return;
        }
        const auto& previous = command.edge == FadeEdge::In ? clip->fade_in : clip->fade_out;
        if (command.fade.duration_us != 0 && command.fade.duration_us != previous.duration_us) {
            const auto edge = command.edge == FadeEdge::In ? clip->start : clip->end();
            Time endpoint = 0;
            const auto delta = command.edge == FadeEdge::In ? command.fade.duration_us : -command.fade.duration_us;
            if (!addTime(edge, delta, endpoint)) {
                fail(EditErrorCode::InvalidTime, {command.clip_id});
                return;
            }
            const auto& opposite = command.edge == FadeEdge::In ? clip->fade_out : clip->fade_in;
            const auto lower = command.edge == FadeEdge::In ? clip->start : clip->start + opposite.duration_us;
            const auto upper = command.edge == FadeEdge::In ? clip->end() - opposite.duration_us : clip->end();
            const auto quantized = boundedBoundary(endpoint, lower, upper, audioOperation({command.clip_id}));
            if (!quantized) {
                fail(EditErrorCode::SourceBounds, {command.clip_id});
                return;
            }
            command.fade.duration_us = command.edge == FadeEdge::In ? *quantized - edge : edge - *quantized;
        }
        if (command.fade.duration_us > 0 &&
            std::any_of(transitions_.begin(), transitions_.end(), [&](const auto& junction) {
                return command.edge == FadeEdge::Out ? junction.outgoing == clip->id : junction.incoming == clip->id;
            })) {
            fail(EditErrorCode::TransitionBoundaryConflict, {command.clip_id});
            return;
        }
        auto fade = command.fade;
        const auto& opposite = command.edge == FadeEdge::In ? clip->fade_out : clip->fade_in;
        fade.duration_us = std::min(fade.duration_us, clip->duration() - opposite.duration_us);
        (command.edge == FadeEdge::In ? clip->fade_in : clip->fade_out) = fade;
    }
    template <typename T> void execute(const T&) {
        fail(EditErrorCode::UnsupportedProfile);
    }
    struct InputMixState {
        Id asset = 0;
        std::optional<InputMixSelection> selection;
        bool decision_required = false;
        uint64_t source_version = 0;
        bool operator==(const InputMixState&) const = default;
    };
    void restoreInputMixes(const std::vector<InputMixState>& states) {
        for (const auto& state : states) {
            const auto found = std::find_if(assets_.begin(), assets_.end(),
                                            [&](const auto& source) { return source.id == state.asset; });
            if (found != assets_.end() && found->source_version == state.source_version) {
                found->input_mix_selection = state.selection;
                found->mix_decision_required = state.decision_required;
            }
        }
    }
    void restoreSourceBindings(const std::vector<std::shared_ptr<const Asset>>& sources) {
        for (const auto& source : sources) {
            const auto found =
                std::find_if(assets_.begin(), assets_.end(), [&](const auto& value) { return value.id == source->id; });
            if (found != assets_.end())
                *found = *source;
        }
    }
    void restoreImportedDefaults(const std::vector<std::shared_ptr<const Asset>>& sources,
                                 const std::vector<InputMixState>& mixes) {
        std::set<Id> ids;
        for (const auto& source : sources)
            ids.insert(source->id);
        for (const auto& mix : mixes)
            ids.insert(mix.asset);
        // A finalized default also affects stream rows absent from an older clip delta.
        for (const auto id : ids)
            if (const auto* source = asset(id); source && !source->mix_decision_required && source->input_mix_selection)
                RebaseImportedAudioDefaults(clips_, id, *source->input_mix_selection);
    }
    struct Command {
        std::vector<std::shared_ptr<const Asset>> sources_before;
        std::vector<std::shared_ptr<const Asset>> sources_after;
        std::vector<InputMixState> mixes_before;
        std::vector<InputMixState> mixes_after;
        std::vector<std::pair<Id, uint64_t>> pending_sources_before;
        std::vector<std::pair<Id, uint64_t>> pending_sources_after;
        std::vector<Clip> before;
        std::vector<Clip> after;
        std::vector<Transition> transitions_before;
        std::vector<Transition> transitions_after;
        std::vector<Track> tracks_before;
        std::vector<Track> tracks_after;
        std::vector<Id> order_before;
        std::vector<Id> order_after;
        ResultRange range_before;
        ResultRange range_after;
        std::vector<Spacer> spacers_before;
        std::vector<Spacer> spacers_after;
        TimelineEnd end_before;
        TimelineEnd end_after;
        RationalFps fps_before;
        RationalFps fps_after;
        int width_before = 0;
        int width_after = 0;
        int height_before = 0;
        int height_after = 0;
        size_t bytes = 0;
    };
    Id nextId() {
        if (next_id_ == (std::numeric_limits<Id>::max)()) {
            fail(EditErrorCode::ResourceLimitExceeded);
            return 0;
        }
        return ++next_id_;
    }
    template <typename T> static std::vector<T> difference(const std::vector<T>& left, const std::vector<T>& right) {
        return detail::EntityDifference(left, right, [](const T& value) {
            if constexpr (requires { value.id; })
                return value.id;
            else
                return value.asset;
        });
    }
    template <typename T>
    static void patchEntities(std::vector<T>& values, const std::vector<T>& removed, const std::vector<T>& inserted) {
        std::erase_if(values, [&](const auto& value) {
            return std::any_of(removed.begin(), removed.end(), [&](const auto& old) { return value.id == old.id; });
        });
        values.insert(values.end(), inserted.begin(), inserted.end());
    }
    void patchTracks(const std::vector<Track>& removed, const std::vector<Track>& inserted,
                     const std::vector<Id>& order) {
        patchEntities(tracks_, removed, inserted);
        std::sort(tracks_.begin(), tracks_.end(), [&](const auto& left, const auto& right) {
            return std::find(order.begin(), order.end(), left.id) < std::find(order.begin(), order.end(), right.id);
        });
    }
    bool validate() {
        std::set<Id> track_ids;
        std::set<Id> clip_ids;
        for (const auto& track : tracks_)
            if (!track.id || !track_ids.insert(track.id).second || !std::isfinite(track.gain_db)) {
                fail(EditErrorCode::InvalidTarget, {track.id});
                return false;
            }
        order(clips_);
        std::set<Id> spacer_ids;
        for (const auto& spacer : spacers_) {
            Time end = 0;
            if (!spacer.id || !spacer_ids.insert(spacer.id).second || !mutableTrack(spacer.track) ||
                spacer.start_us < 0 || spacer.duration_us <= 0 || !addTime(spacer.start_us, spacer.duration_us, end)) {
                fail(EditErrorCode::InvalidTime, {spacer.id});
                return false;
            }
            for (const auto& clip : clips_)
                if (clip.track == spacer.track && clip.start < end && clip.end() > spacer.start_us) {
                    fail(EditErrorCode::UnsupportedOverlap, {spacer.id, clip.id});
                    return false;
                }
            for (const auto& other : spacers_)
                if (other.id != spacer.id && other.track == spacer.track && other.start_us < end &&
                    other.end() > spacer.start_us) {
                    fail(EditErrorCode::UnsupportedOverlap, {spacer.id, other.id});
                    return false;
                }
        }
        if (timeline_end_.mode == TimelineEndMode::FixedEnd)
            timeline_end_.end_us = duration();
        for (const auto& clip : clips_) {
            const auto* source = asset(clip.asset);
            const auto* track = mutableTrack(clip.track);
            Time end = 0;
            if (!clip.id || spacer_ids.contains(clip.id) || !clip_ids.insert(clip.id).second || !source || !track) {
                fail(EditErrorCode::InvalidTarget, {clip.id});
                return false;
            }
            Time source_begin = 0;
            Time source_end = source->duration;
            if (clip.stream) {
                if (!source->source_descriptor || clip.stream->asset_id != clip.asset) {
                    fail(EditErrorCode::SourceChanged, {clip.id});
                    return false;
                }
                const auto& streams = source->source_descriptor->streams;
                const auto stream = std::find_if(streams.begin(), streams.end(), [&](const auto& candidate) {
                    return candidate.ref.stream_identity == clip.stream->stream_identity &&
                           candidate.ref.container_index == clip.stream->container_index &&
                           candidate.ref.kind == clip.stream->kind;
                });
                if (stream == streams.end()) {
                    fail(EditErrorCode::SourceChanged, {clip.id});
                    return false;
                }
                source_begin = stream->source_span.in_us;
                source_end = stream->source_span.out_us;
            }
            if (clip.source_in < source_begin || clip.source_out <= clip.source_in || clip.source_out > source_end ||
                clip.start < 0 || !addTime(clip.start, clip.source_out - clip.source_in, end)) {
                fail(EditErrorCode::SourceBounds, {clip.id});
                return false;
            }
            if (clip.stream &&
                ((clip.stream->kind == engine::TimelineStreamKind::Audio) != (track->type == TrackType::Audio))) {
                fail(EditErrorCode::WrongTrackKind, {clip.id});
                return false;
            }
            if (!engine::ValidGainEnvelope(clip.gain_envelope, clip.gain_db) ||
                !engine::ValidTransform(clip.transform, clip.transform_channels) ||
                !engine::ValidChannel(clip.opacity_channel, 0, 1) || !std::isfinite(clip.gain_db) ||
                !std::isfinite(clip.opacity) || clip.opacity < 0 || clip.opacity > 1) {
                fail(EditErrorCode::NonfiniteValue, {clip.id});
                return false;
            }
        }
        if (!normalizeJunctions())
            return false;
        for (auto& clip : clips_)
            if (!fitFades(clip))
                return false;
        const auto total = duration();
        result_range_.in_us = std::clamp(result_range_.in_us, Time{0}, total);
        result_range_.out_us = result_range_.out_mode == ResultOutMode::FollowTimelineEnd
                                   ? 0
                                   : std::clamp(result_range_.out_us, result_range_.in_us, total);
        return !last_error_;
    }
    static size_t sourceBindingBytes(const Asset& source) {
        size_t bytes = sizeof(Asset) + source.path.capacity() * sizeof(wchar_t) + source.name.capacity();
        bytes += source.markers.capacity() * sizeof(RecordingMarker);
        for (const auto& marker : source.markers)
            bytes += marker.label.capacity();
        if (source.input_mix_selection)
            bytes += source.input_mix_selection->selected_stream_identities.capacity() * sizeof(engine::AudioTrackId);
        if (source.monitor_selection)
            bytes += source.monitor_selection->tracks.capacity() * sizeof(engine::MonitorTrackSelection);
        if (source.original_recipe)
            bytes += source.original_recipe->streams.capacity() * sizeof(StreamRef);
        if (source.source_descriptor) {
            bytes += sizeof(ValidatedSourceDescriptor);
            bytes += source.source_descriptor->streams.capacity() * sizeof(SourceStreamDescriptor);
            for (const auto& stream : source.source_descriptor->streams)
                bytes += stream.name.capacity() + stream.role.capacity() + stream.codec.codec_id.capacity() +
                         stream.codec.codec_private.capacity() + stream.codec.channel_layout.capacity() +
                         stream.source_ids.capacity() * sizeof(engine::AudioSourceId);
        }
        return bytes;
    }
    static size_t commandBytes(const Command& command) {
        size_t bytes =
            sizeof(Command) + (command.before.capacity() + command.after.capacity()) * sizeof(Clip) +
            (command.transitions_before.capacity() + command.transitions_after.capacity()) * sizeof(Transition) +
            (command.tracks_before.capacity() + command.tracks_after.capacity()) * sizeof(Track) +
            (command.spacers_before.capacity() + command.spacers_after.capacity()) * sizeof(Spacer) +
            (command.order_before.capacity() + command.order_after.capacity()) * sizeof(Id);
        bytes += (command.sources_before.capacity() + command.sources_after.capacity()) *
                 sizeof(std::shared_ptr<const Asset>);
        const auto channelBytes = [](const Clip& clip) {
            size_t total = (clip.opacity_channel.keys.capacity() + clip.gain_envelope.channel.keys.capacity()) *
                               sizeof(engine::PropertyKey) +
                           clip.gain_envelope.ranges.capacity() * sizeof(engine::RangeGainRamp);
            for (const auto& channel : clip.transform_channels)
                total += channel.keys.capacity() * sizeof(engine::PropertyKey);
            return total;
        };
        for (const auto& clip : command.before)
            bytes += channelBytes(clip);
        for (const auto& clip : command.after)
            bytes += channelBytes(clip);
        for (const auto& source : command.sources_before)
            bytes += sourceBindingBytes(*source);
        for (const auto& source : command.sources_after)
            bytes += sourceBindingBytes(*source);
        bytes += (command.mixes_before.capacity() + command.mixes_after.capacity()) * sizeof(InputMixState);
        bytes += (command.pending_sources_before.capacity() + command.pending_sources_after.capacity()) *
                 sizeof(std::pair<Id, uint64_t>);
        for (const auto& state : command.mixes_before)
            if (state.selection)
                bytes += state.selection->selected_stream_identities.capacity() * sizeof(engine::AudioTrackId);
        for (const auto& state : command.mixes_after)
            if (state.selection)
                bytes += state.selection->selected_stream_identities.capacity() * sizeof(engine::AudioTrackId);
        for (const auto& track : command.tracks_before)
            bytes += track.name.capacity();
        for (const auto& track : command.tracks_after)
            bytes += track.name.capacity();
        return bytes;
    }
    bool publish(Workspace& candidate, Id mix_asset = 0) {
        if (!candidate.validate() || !candidate.checkLocks(*snapshot())) {
            last_error_ = candidate.last_error_;
            return false;
        }
        std::vector<std::shared_ptr<const Asset>> before_sources;
        std::vector<std::shared_ptr<const Asset>> after_sources;
        for (const auto id : candidate.source_binding_changes_) {
            const auto* before = asset(id);
            const auto* after = candidate.asset(id);
            if (!before || !after)
                return false;
            before_sources.push_back(std::make_shared<const Asset>(*before));
            after_sources.push_back(std::make_shared<const Asset>(*after));
        }
        std::vector<InputMixState> before_mixes;
        std::vector<InputMixState> after_mixes;
        if (mix_asset) {
            const auto* before = asset(mix_asset);
            const auto* after = candidate.asset(mix_asset);
            if (!before || !after)
                return false;
            before_mixes.push_back(
                {mix_asset, before->input_mix_selection, before->mix_decision_required, before->source_version});
            after_mixes.push_back(
                {mix_asset, after->input_mix_selection, after->mix_decision_required, after->source_version});
        }
        if (before_sources.empty() && before_mixes == after_mixes && candidate.clips_ == clips_ &&
            candidate.transitions_ == transitions_ && candidate.tracks_ == tracks_ &&
            candidate.result_range_ == result_range_ && candidate.spacers_ == spacers_ &&
            candidate.timeline_end_ == timeline_end_ && candidate.output_fps_ == output_fps_ &&
            candidate.output_width_ == output_width_ && candidate.output_height_ == output_height_)
            return false;
        if (!candidate_mode_) {
            if (revision_ == (std::numeric_limits<Revision>::max)()) {
                fail(EditErrorCode::ResourceLimitExceeded);
                return false;
            }
            Command command;
            command.sources_before = before_sources;
            command.sources_after = after_sources;
            command.mixes_before = difference(before_mixes, after_mixes);
            command.mixes_after = difference(after_mixes, before_mixes);
            command.before = difference(clips_, candidate.clips_);
            command.after = difference(candidate.clips_, clips_);
            const auto pending_sources = [](const auto& assets, const auto& clips) {
                std::unordered_map<Id, uint64_t> pending;
                for (const auto& source : assets)
                    if (source.mix_decision_required)
                        pending.emplace(source.id, source.source_version);
                std::set<std::pair<Id, uint64_t>> contexts;
                for (const auto& clip : clips)
                    if (const auto source = pending.find(clip.asset); source != pending.end())
                        contexts.emplace(clip.asset, source->second);
                return std::vector<std::pair<Id, uint64_t>>(contexts.begin(), contexts.end());
            };
            command.pending_sources_before = pending_sources(assets_, command.before);
            command.pending_sources_after = pending_sources(candidate.assets_, command.after);
            command.transitions_before = difference(transitions_, candidate.transitions_);
            command.transitions_after = difference(candidate.transitions_, transitions_);
            command.tracks_before = difference(tracks_, candidate.tracks_);
            command.tracks_after = difference(candidate.tracks_, tracks_);
            for (const auto& track : tracks_)
                command.order_before.push_back(track.id);
            for (const auto& track : candidate.tracks_)
                command.order_after.push_back(track.id);
            command.range_before = result_range_;
            command.range_after = candidate.result_range_;
            command.spacers_before = difference(spacers_, candidate.spacers_);
            command.spacers_after = difference(candidate.spacers_, spacers_);
            command.end_before = timeline_end_;
            command.end_after = candidate.timeline_end_;
            command.fps_before = output_fps_;
            command.fps_after = candidate.output_fps_;
            command.width_before = output_width_;
            command.width_after = candidate.output_width_;
            command.height_before = output_height_;
            command.height_after = candidate.output_height_;
            command.bytes = commandBytes(command);
            if (command.bytes > kHistoryBudget) {
                fail(EditErrorCode::ResourceLimitExceeded);
                return false;
            }
            while (history_.size() > cursor_) {
                history_bytes_ -= history_.back().bytes;
                history_.pop_back();
            }
            while (!history_.empty() && history_bytes_ > kHistoryBudget - command.bytes) {
                history_bytes_ -= history_.front().bytes;
                history_.erase(history_.begin());
                --cursor_;
            }
            history_bytes_ += command.bytes;
            history_.push_back(std::move(command));
            ++cursor_;
            ++revision_;
        }
        restoreSourceBindings(after_sources);
        restoreInputMixes(after_mixes);
        clips_ = std::move(candidate.clips_);
        tracks_ = std::move(candidate.tracks_);
        transitions_ = std::move(candidate.transitions_);
        result_range_ = candidate.result_range_;
        spacers_ = std::move(candidate.spacers_);
        timeline_end_ = candidate.timeline_end_;
        output_fps_ = candidate.output_fps_;
        output_width_ = candidate.output_width_;
        output_height_ = candidate.output_height_;
        next_id_ = candidate.next_id_;
        source_version_high_watermark_ = candidate.source_version_high_watermark_;
        selection_ = candidate.selection_;
        seek(playhead_);
        snapshot_cache_.reset();
        return true;
    }
    static bool linked(const Clip& a, const Clip& b) {
        return a.id == b.id || (a.group && a.group == b.group);
    }
    static void order(std::vector<Clip>& clips) {
        std::sort(clips.begin(), clips.end(), [](const auto& a, const auto& b) {
            if (a.track != b.track)
                return a.track < b.track;
            if (a.start != b.start)
                return a.start < b.start;
            return a.id < b.id;
        });
    }
    static void order(std::vector<Transition>& junctions) {
        std::sort(junctions.begin(), junctions.end(),
                  [](const auto& left, const auto& right) { return left.id < right.id; });
    }
    bool commit(std::vector<Clip> after, Id selection) {
        return commit(std::move(after), selection, transitions_);
    }
    bool commit(std::vector<Clip> after, Id selection, std::vector<Transition> transitions) {
        auto candidate = workingCopy();
        candidate.clips_ = std::move(after);
        candidate.selection_ = selection;
        candidate.transitions_ = std::move(transitions);
        return publish(candidate);
    }
    void apply(const std::vector<Clip>& remove, const std::vector<Clip>& add) {
        std::erase_if(clips_, [&remove](const auto& c) {
            return std::any_of(remove.begin(), remove.end(), [&c](const auto& r) { return r.id == c.id; });
        });
        clips_.insert(clips_.end(), add.begin(), add.end());
        order(clips_);
    }
    static constexpr size_t kHistoryBudget = 64 * 1024 * 1024;
    Revision revision_ = 0;
    size_t history_bytes_ = 0;
    ResultRange result_range_;
    std::vector<Spacer> spacers_;
    TimelineEnd timeline_end_;
    bool auto_crossfade_ = true;
    RationalFps output_fps_;
    int output_width_ = 0;
    int output_height_ = 0;
    bool candidate_mode_ = false;
    std::optional<EditError> last_error_;
    mutable std::shared_ptr<const EditSnapshot> snapshot_cache_;
    Id next_id_ = 0;
    uint64_t monitoring_revision_ = 0;
    Id selection_ = 0;
    Time playhead_ = 0;
    std::vector<Asset> assets_;
    std::vector<Id> source_binding_changes_;
    uint64_t source_version_high_watermark_ = 0;
    std::vector<Track> tracks_;
    std::set<Id> locked_tracks_;
    std::vector<Clip> clips_;
    std::vector<Transition> transitions_;
    std::vector<Command> history_;
    size_t cursor_ = 0;
};

inline EditPreview PreviewEdit(const EditSnapshot& snapshot, const EditCommand& command) {
    Workspace candidate;
    candidate.next_id_ = snapshot.id_high_watermark;
    candidate.tracks_ = snapshot.tracks;
    candidate.clips_ = snapshot.clips;
    candidate.transitions_ = snapshot.junctions;
    candidate.result_range_ = snapshot.result_range;
    candidate.spacers_ = snapshot.spacers;
    candidate.locked_tracks_.insert(snapshot.locked_track_ids.begin(), snapshot.locked_track_ids.end());
    candidate.timeline_end_ = snapshot.timeline_end;
    candidate.output_fps_ = snapshot.output_fps;
    candidate.output_width_ = snapshot.output_width;
    candidate.output_height_ = snapshot.output_height;
    candidate.revision_ = snapshot.revision;
    candidate.source_version_high_watermark_ = snapshot.source_version_high_watermark;
    candidate.candidate_mode_ = true;
    for (const auto& asset : snapshot.assets)
        candidate.assets_.push_back(*asset);
    std::visit([&](const auto& value) { candidate.execute(value); }, command);
    const auto valid = !candidate.last_error_ && candidate.validate() && candidate.checkLocks(snapshot);
    std::vector<std::shared_ptr<const Asset>> source_bindings;
    if (valid)
        for (const auto id : candidate.source_binding_changes_)
            source_bindings.push_back(std::make_shared<const Asset>(*candidate.asset(id)));
    return {snapshot.revision,
            valid,
            candidate.last_error_,
            std::move(candidate.tracks_),
            std::move(candidate.clips_),
            std::move(candidate.transitions_),
            0,
            std::move(candidate.spacers_),
            candidate.timeline_end_,
            std::move(source_bindings)};
}

} // namespace exosnap::edit
