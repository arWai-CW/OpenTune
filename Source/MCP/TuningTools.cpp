#include "TuningTools.h"
#include "Reference/PitchReferenceSnapshot.h"

#include <initializer_list>
#include <stdexcept>
#include <tuple>

namespace OpenTune::MCP {
namespace {

using juce::String;
using juce::var;
using Array = juce::Array<var>;

var object(std::initializer_list<std::pair<const char*, var>> fields)
{
    auto value = std::make_unique<juce::DynamicObject>();
    for (const auto& field : fields)
        value->setProperty(field.first, field.second);
    return var(value.release());
}

double number(const var& args, const char* field, double fallback, double min = 0.0, double max = 1e8)
{
    const auto value = args.getProperty(field, {});
    if (!args.getDynamicObject()->hasProperty(field))
        return fallback;
    if (!(value.isDouble() || value.isInt() || value.isInt64())
        || !std::isfinite(double(value)) || double(value) < min || double(value) > max)
        throw std::invalid_argument(String(field).toStdString() + " is outside its numeric range");
    return double(value);
}

int integer(const var& args, const char* field, int fallback, int min, int max)
{
    const auto value = number(args, field, fallback, min, max);
    if (std::floor(value) != value)
        throw std::invalid_argument(String(field).toStdString() + " must be an integer");
    return static_cast<int>(value);
}

bool voiced(double hz) { return std::isfinite(hz) && hz > 0; }
double cents(double hz, double base) { return 1200 * std::log2(hz / base); }
var hzOrNull(double hz) { return voiced(hz) ? var(hz) : var(); }

struct Range {
    double start, end;
    bool valid() const { return start < end; }
    double duration() const { return end - start; }
};

Range intersect(Range a, Range b)
{
    return { std::max(a.start, b.start), std::min(a.end, b.end) };
}

Range clipRange(const Clip& clip)
{
    return {clip.projection.timelineStartSeconds, clip.projection.timelineEndSeconds()};
}

Range requestedRange(const var& args, Range fallback)
{
    const Range range{number(args, "startSeconds", fallback.start, -1e8),
                      number(args, "endSeconds", fallback.end, -1e8)};
    if (!range.valid())
        throw std::invalid_argument("endSeconds must be greater than startSeconds");
    return range;
}

double toTimeline(const Clip& clip, double source)
{
    return clip.projection.projectContentTimeToTimeline(
        clip.content->timeGrid->tauForward(source));
}

F0FrameRange framesInRange(const Clip& clip, const F0Timeline& timeline, Range range)
{
    if (!range.valid() || timeline.isEmpty())
        return {};
    const auto toFrame = [&](double time) {
        return timeline.exclusiveFrameAt(clip.content->timeGrid->tauInverse(
            clip.projection.projectTimelineTimeToContent(time)) - 1e-9);
    };
    return {toFrame(range.start), toFrame(range.end)};
}

Range noteRange(const Clip& clip, const Note& note)
{
    return intersect(clipRange(clip), {toTimeline(clip, note.startTime), toTimeline(clip, note.endTime)});
}

var describeClip(const Clip& clip)
{
    return object({{"clipId", clip.id}, {"trackId", clip.trackId}, {"name", clip.name.substring(0, 256)},
                   {"startSeconds", clipRange(clip).start}, {"endSeconds", clipRange(clip).end},
                   {"f0Available", clip.content != nullptr && clip.content->hasUsableOriginalF0()},
                   {"referenceF0Available", clip.referenceCurve != nullptr}});
}

var describeTrack(const Track& track)
{
    return object({{"trackId", track.id}, {"name", track.name.substring(0, 256)}, {"isReference", track.reference}});
}

const Clip& findClip(const Catalog& catalog, const var& args)
{
    const auto id = args.getProperty("clipId", {});
    if (!id.isString())
        throw std::invalid_argument("clipId must be a string");
    for (const auto& clip : catalog.clips)
        if (clip.id == id.toString())
            return clip;
    throw std::invalid_argument("Unknown clipId; call list_tracks first");
}

var listNotes(const Catalog& catalog, const Clip& clip, Range range, int offset, int limit)
{
    Array out;
    bool more = false;
    if (clip.content != nullptr && clip.content->timeGrid != nullptr)
        for (std::size_t index = 0; index < clip.content->notes.size(); ++index) {
            const auto& note = clip.content->notes[index];
            const auto visible = noteRange(clip, note);
            if (!intersect(range, visible).valid())
                continue;
            if (offset > 0) {
                --offset;
                continue;
            }
            if (out.size() == limit) {
                more = true;
                break;
            }
            out.add(describeNote(clip, index));
        }
    auto result = object({{"clipId", clip.id}, {"notes", out}, {"hasMore", more},
                         {"editRevision", noteEditRevision(catalog, clip)}});
    if (clip.content && clip.content->timeGrid) {
        const auto& shift = clip.content->pitchShiftSettings;
        result.getDynamicObject()->setProperty("pitchShift", object({{"semitones", shift.semitone},
            {"cents", shift.cents}, {"formantSemitones", shift.formantSemitones}}));
    }
    return result;
}

var readTimeHandles(const Clip& clip, Range range, int offset, int limit)
{
    Array out;
    bool more = false;
    if (clip.content && clip.content->timeGrid && range.valid())
        for (const auto& handle : clip.content->timeGrid->handles()) {
            const auto time = clip.projection.projectContentTimeToTimeline(handle.output_seconds);
            if (time < range.start || time > range.end)
                continue;
            if (offset > 0) {
                --offset;
                continue;
            }
            if (out.size() == limit) {
                more = true;
                break;
            }
            out.add(object({{"handleId", String(static_cast<juce::uint64>(handle.id))},
                            {"timeSeconds", time}, {"endpoint", handle.isEndpoint()}}));
        }
    return object({{"clipId", clip.id}, {"handles", out}, {"hasMore", more}});
}

var readCleanupRegions(const Clip& clip, Range range, int offset, int limit)
{
    Array out;
    bool more = false;
    if (clip.content && clip.content->timeGrid)
        for (std::size_t i = 0; i < clip.content->vocalCleanup.size(); ++i) {
            const auto& region = clip.content->vocalCleanup[i];
            const auto visible = intersect(range, {toTimeline(clip, region.begin), toTimeline(clip, region.end)});
            if (!visible.valid())
                continue;
            if (offset > 0) {
                --offset;
                continue;
            }
            if (out.size() == limit) {
                more = true;
                break;
            }
            out.add(object({{"regionIndex", static_cast<juce::int64>(i)}, {"startSeconds", visible.start},
                {"endSeconds", visible.end}, {"kind", region.kind == VocalCleanup::Kind::Breath ? "breath" : "sibilant"},
                {"gainDb", region.gainDb}}));
        }
    return object({{"clipId", clip.id}, {"regions", out}, {"hasMore", more}});
}

enum class CurveKind { original, corrected, reference };

var readCurve(const Clip& clip, Range range, int frameHop, int limit, CurveKind kind)
{
    const auto curve = kind == CurveKind::reference ? clip.referenceCurve
        : clip.content != nullptr ? clip.content->pitchCurve : nullptr;
    if (!curve || !clip.content || !clip.content->timeGrid || F0Timeline::forCurve(*curve).isEmpty())
        return object({{"clipId", clip.id}, {"available", false}, {"frames", Array{}}});
    const auto timeline = F0Timeline::forCurve(*curve);
    const auto frames = framesInRange(clip, timeline, intersect(range, clipRange(clip)));
    Array out;
    int frame = frames.startFrame;
    for (; frame < frames.endFrameExclusive && out.size() < limit; frame += frameHop) {
        float hz = curve->getOriginalF0()[static_cast<size_t>(frame)];
        if (kind != CurveKind::original)
            curve->forEachEffectiveF0Span(frame, frame + 1,
                static_cast<float>(clip.content->pitchShiftSettings.getPitchRatio()),
                [&](int, const float* data, int, float gain) { hz = *data * gain; });
        out.add(Array{toTimeline(clip, timeline.timeAtFrame(frame)), hzOrNull(hz)});
    }
    auto result = object({{"clipId", clip.id}, {"available", true}, {"frames", out},
                   {"nextStartSeconds", frame < frames.endFrameExclusive
                        ? var(toTimeline(clip, timeline.timeAtFrame(frame))) : var()}});
    if (kind == CurveKind::reference)
        result.getDynamicObject()->setProperty("variant", curve == clip.content->pitchCurve ? "original" : "isolated_lead");
    return result;
}

struct Moments {
    int count = 0;
    double sum = 0, sumSquares = 0;
    void add(double value) { ++count; sum += value; sumSquares += value * value; }
    double mean() const { return count == 0 ? 0 : sum / count; }
    double spread() const { return count == 0 ? 0 : std::sqrt(std::max(0.0, sumSquares / count - mean() * mean())); }
    var value() const { return count == 0 ? var() : var(mean()); }
};

struct Measurements {
    Moments body, onset, tail, originalPaired, correctedPaired;
    double firstVoiced = 0, lastVoicedEnd = 0;
    int voicedFrames = 0;
};

Measurements measure(const Clip& clip, const PitchCurveSnapshot& curve, Range range,
                     double target, double edgeSeconds)
{
    Measurements result;
    const auto timeline = F0Timeline::forCurve(curve);
    const auto frames = framesInRange(clip, timeline, range);
    const auto edge = std::min(edgeSeconds, range.duration() * 0.25);
    const auto ratio = static_cast<float>(clip.content->pitchShiftSettings.getPitchRatio());
    curve.forEachEffectiveF0Span(frames.startFrame, frames.endFrameExclusive, ratio,
        [&](int start, const float* data, int count, float gain) {
            for (int i = 0; i < count; ++i) {
                const auto hz = data[i] * gain;
                if (!voiced(hz))
                    continue;
                const int frame = start + i;
                const double time = toTimeline(clip, timeline.timeAtFrame(frame));
                const double delta = cents(hz, target);
                if (result.voicedFrames++ == 0)
                    result.firstVoiced = time;
                result.lastVoicedEnd = std::min(range.end, toTimeline(clip, timeline.timeAtFrame(frame + 1)));
                if (time < range.start + edge - 1e-9)
                    result.onset.add(delta);
                else if (time >= range.end - edge - 1e-9)
                    result.tail.add(delta);
                else {
                    result.body.add(delta);
                    const auto original = curve.getOriginalF0()[static_cast<size_t>(frame)];
                    if (voiced(original)) {
                        result.originalPaired.add(cents(original, target));
                        result.correctedPaired.add(delta);
                    }
                }
            }
        });
    return result;
}

struct ReferenceNote {
    const Clip* clip;
    Range range;
};

std::vector<ReferenceNote> referenceNotes(const Catalog& catalog, const Clip& target, Range range)
{
    std::vector<ReferenceNote> result;
    const auto canOverlap = [range](Range candidate) {
        return candidate.valid() && candidate.end >= range.start && candidate.start <= range.end;
    };
    for (const auto& clip : catalog.clips) {
        if (clip.trackId == target.trackId || !clip.referenceCurve || !clip.content || !clip.content->timeGrid
            || !canOverlap(clipRange(clip)))
            continue;
        const auto& stored = clip.content->notes;
        const bool shouldSegment = clip.referenceCurve != clip.content->pitchCurve
            || (!clip.content->noteTopologyInitialized && stored.empty());
        const auto generated = shouldSegment
            ? segmentPitchReferenceNotes(*clip.referenceCurve,
                static_cast<float>(clip.content->pitchShiftSettings.getPitchRatio())) : std::vector<Note>{};
        for (const auto& note : shouldSegment ? generated : stored) {
            const auto visible = noteRange(clip, note);
            if (note.isVoiced && canOverlap(visible))
                result.push_back({&clip, visible});
        }
    }
    return result;
}

var check(const Catalog& catalog, const Clip& clip, const var& args, Range range, int offset, int limit,
          const std::vector<std::size_t>* indices = nullptr)
{
    const auto pitchThreshold = number(args, "offPitchCents", 25, 0, 1200);
    const auto edgePitchThreshold = number(args, "edgeCents", 65, 0, 1200);
    const auto edgeTimeThreshold = number(args, "edgeMs", 35, 0, 1000);
    const auto referencePitchThreshold = number(args, "referenceCents", 35, 0, 1200);
    const auto referenceTimeThreshold = number(args, "referenceMs", 45, 0, 1000);
    const auto matchSeconds = number(args, "referenceMatchMs", 180, 0, 1000) / 1000;
    const auto edgeSeconds = number(args, "edgeWindowMs", 60, 1, 250) / 1000;
    const auto minOriginalSpread = number(args, "minOriginalVariationCents", 18, 0, 1200);
    const auto retainedSpread = number(args, "maxRetainedVariationRatio", 0.25, 0, 1);

    Array findings;
    bool more = false;
    const bool available = clip.content && clip.content->timeGrid && clip.content->hasUsableOriginalF0();
    if (available) {
        std::vector<std::tuple<Range, float, std::size_t>> selectedNotes;
        for (std::size_t index = 0; index < clip.content->notes.size(); ++index) {
            if (indices && std::find(indices->begin(), indices->end(), index) == indices->end())
                continue;
            const auto& note = clip.content->notes[index];
            const auto target = note.getAdjustedPitch();
            const auto body = noteRange(clip, note);
            if (!note.isVoiced || !voiced(target) || !intersect(body, range).valid())
                continue;
            if (offset > 0) {
                --offset;
                continue;
            }
            if (selectedNotes.size() == static_cast<size_t>(limit)) {
                more = true;
                break;
            }
            selectedNotes.emplace_back(body, target, index);
        }
        std::vector<ReferenceNote> refs;
        if (!selectedNotes.empty()) {
            auto bounds = std::get<0>(selectedNotes.front());
            for (const auto& [body, target, index] : selectedNotes) {
                bounds.start = std::min(bounds.start, body.start);
                bounds.end = std::max(bounds.end, body.end);
            }
            refs = referenceNotes(catalog, clip, {bounds.start - matchSeconds, bounds.end + matchSeconds});
        }
        for (const auto& [body, target, index] : selectedNotes) {
            const auto measured = measure(clip, *clip.content->pitchCurve, body, target, edgeSeconds);
            const bool hasBody = measured.body.count > 0;
            const auto firstGap = (measured.firstVoiced - body.start) * 1000;
            const auto lastGap = (body.end - measured.lastVoicedEnd) * 1000;
            const auto onset = measured.onset.mean() - measured.body.mean();
            const auto tail = measured.tail.mean() - measured.body.mean();
            const bool comparableVariation = measured.originalPaired.count >= 5;
            const auto originalSpread = measured.originalPaired.spread();
            const auto correctedSpread = measured.correctedPaired.spread();
            const bool overCorrected = comparableVariation && originalSpread > 0
                && originalSpread >= minOriginalSpread && correctedSpread / originalSpread <= retainedSpread;

            const ReferenceNote* match = nullptr;
            double bestOverlap = 0, bestDistance = 0;
            for (const auto& ref : refs) {
                const auto overlap = std::max(0.0, intersect(ref.range, body).duration());
                const auto distance = std::abs(ref.range.start - body.start);
                if (overlap == 0 && distance > matchSeconds)
                    continue;
                if (!match || overlap > bestOverlap || (overlap == bestOverlap && distance < bestDistance)) {
                    match = &ref;
                    bestOverlap = overlap;
                    bestDistance = distance;
                }
            }
            var reference;
            if (match) {
                const auto ref = measure(*match->clip, *match->clip->referenceCurve, match->range, target, edgeSeconds);
                const auto delta = measured.body.mean() - ref.body.mean();
                const auto start = (body.start - match->range.start) * 1000;
                const auto end = (body.end - match->range.end) * 1000;
                const bool comparable = hasBody && ref.body.count > 0;
                reference = object({{"clipId", match->clip->id},
                    {"pitchDeltaCents", comparable ? var(delta) : var()},
                    {"onsetDeltaMs", start}, {"offsetDeltaMs", end},
                    {"pitchMismatch", comparable && std::abs(delta) > referencePitchThreshold},
                    {"timingMismatch", std::max(std::abs(start), std::abs(end)) > referenceTimeThreshold}});
            }
            findings.add(object({{"startSeconds", body.start}, {"endSeconds", body.end}, {"targetHz", target},
                {"voicedFrames", measured.voicedFrames}, {"bodyDeviationCents", measured.body.value()},
                {"offPitch", hasBody && std::abs(measured.body.mean()) > pitchThreshold},
                {"overCorrected", overCorrected},
                {"originalVariationCents", comparableVariation ? var(originalSpread) : var()},
                {"correctedVariationCents", comparableVariation ? var(correctedSpread) : var()},
                {"onsetDeltaCents", hasBody && measured.onset.count ? var(onset) : var()},
                {"tailDeltaCents", hasBody && measured.tail.count ? var(tail) : var()},
                {"onsetUnvoicedMs", measured.voicedFrames ? var(firstGap) : var()},
                {"tailUnvoicedMs", measured.voicedFrames ? var(lastGap) : var()},
                {"oddOnset", (hasBody && measured.onset.count && std::abs(onset) > edgePitchThreshold)
                     || (measured.voicedFrames && firstGap > edgeTimeThreshold)},
                {"oddTail", (hasBody && measured.tail.count && std::abs(tail) > edgePitchThreshold)
                     || (measured.voicedFrames && lastGap > edgeTimeThreshold)},
                {"reference", reference}}));
            if (indices)
                findings.getReference(findings.size() - 1).getDynamicObject()->setProperty(
                    "noteIndex", static_cast<juce::int64>(index));
        }
    }
    return object({{"clipId", clip.id}, {"available", available}, {"notes", findings}, {"hasMore", more}});
}

var tool(const char* name, const char* description, var properties, Array required = {})
{
    return object({{"name", name}, {"description", description},
                   {"inputSchema", object({{"type", "object"}, {"properties", properties}, {"required", required}})},
                   {"annotations", object({{"readOnlyHint", true}, {"openWorldHint", false}})}});
}

} // namespace

String noteEditRevision(const Catalog& catalog, const Clip& clip)
{
    if (!clip.key.isValid() || !clip.content || catalog.sessionId.isEmpty())
        return {};
    String geometry = catalog.sessionId;
    geometry << ':' << static_cast<juce::uint64>(catalog.contentEpoch);
    for (const auto& placement : catalog.clips) {
        const auto& p = placement.projection;
        geometry << '|' << placement.id << ':' << placement.trackId << ':'
                 << static_cast<int>(placement.key.domainKind) << ':'
                 << static_cast<juce::uint64>(placement.key.objectId) << ':'
                 << static_cast<juce::uint64>(placement.key.sourceWindowDiscriminator) << ':'
                 << String(p.timelineStartSeconds, 17) << ':' << String(p.timelineDurationSeconds, 17) << ':'
                 << String(p.contentStartSeconds, 17) << ':' << String(p.contentDurationSeconds, 17);
    }
    const auto& content = *clip.content;
    String token;
    token << String::toHexString(geometry.hashCode64()) << ':' << clip.id << ':'
          << static_cast<juce::uint64>(content.contentRevision) << ':'
          << static_cast<juce::uint64>(content.notesRevision) << ':'
          << static_cast<juce::uint64>(content.pitchRevision) << ':'
          << static_cast<juce::uint64>(content.timeGridRevision);
    const auto& key = content.detectedKey;
    if (key.origin == Origin::Manual && key.scale != Scale::Chromatic)
        token << ":scale:" << static_cast<int>(key.root) << ':' << static_cast<int>(key.scale);
    String cleanup;
    for (const auto& region : content.vocalCleanup)
        cleanup << '|' << String(region.begin, 17) << ':' << String(region.end, 17) << ':'
                << static_cast<int>(region.kind) << ':' << String(region.gainDb, 9)
                << ':' << String(region.fadeInOffset, 17) << ':' << String(region.fadeOutOffset, 17);
    token << ':' << String::toHexString(cleanup.hashCode64());
    return token;
}

var describeNote(const Clip& clip, std::size_t index)
{
    const auto& note = clip.content->notes[index];
    const auto visible = noteRange(clip, note);
    var eq;
    if (note.eq) {
        constexpr const char* types[]{"lowCut", "lowShelf", "peak", "highShelf", "highCut"};
        Array filters;
        for (const auto& filter : note.eq->filters)
            if (filter.isValid())
                filters.add(object({{"type", types[static_cast<int>(filter.type)]},
                    {"frequencyHz", filter.frequencyHz}, {"gainDb", filter.gainDb}, {"q", filter.q},
                    {"paletteSlot", filter.paletteSlot}, {"bypassed", filter.bypassed}}));
        eq = object({{"active", note.eq->active}, {"filters", filters}});
    }
    return object({{"noteIndex", static_cast<juce::int64>(index)},
                   {"startSeconds", visible.start}, {"endSeconds", visible.end},
                   {"pitchHz", hzOrNull(note.pitch)}, {"targetHz", hzOrNull(note.getAdjustedPitch())},
                   {"originalPitchHz", hzOrNull(note.originalPitch)}, {"voiced", note.isVoiced},
                   {"pitchOffsetSemitones", note.pitchOffset}, {"retuneSpeed", note.retuneSpeed},
                   {"vibratoDepth", note.vibratoDepth}, {"vibratoRateHz", note.vibratoRate},
                   {"pitchDriftScale", note.pitchDriftScale}, {"flexTuneCents", note.flexTuneCents},
                   {"humanize", note.humanize}, {"outgoingTransitionSeconds", note.outgoingTransitionSeconds},
                   {"gainDb", clip.content->volumeEnvelope.evalNoteGain(note.startTime, note.endTime)}, {"eq", eq}});
}

var checkEditedNotes(const Catalog& catalog, const Clip& clip, const std::vector<std::size_t>& indices)
{
    return check(catalog, clip, object({}), clipRange(clip), 0, static_cast<int>(indices.size()), &indices);
}

var listTools()
{
    const auto type = [](const char* value) { return object({{"type", value}}); };
    const auto properties = [&](bool curve, bool thresholds) {
        auto fields = object({{"clipId", type("string")}, {"startSeconds", type("number")},
                              {"endSeconds", type("number")}, {"limit", type("integer")}});
        auto* obj = fields.getDynamicObject();
        if (curve)
            obj->setProperty("frameHop", type("integer"));
        else
            obj->setProperty("offset", type("integer"));
        if (thresholds)
            for (const auto* key : {"offPitchCents", "edgeCents", "edgeMs", "referenceCents", "referenceMs",
                                    "referenceMatchMs", "edgeWindowMs", "minOriginalVariationCents",
                                    "maxRetainedVariationRatio"})
                obj->setProperty(key, type("number"));
        return fields;
    };
    return object({{"tools", Array{
        tool("list_tracks", "List tracks and placed clips in this editor.", object({
            {"clipOffset", type("integer")}, {"trackOffset", type("integer")}, {"limit", type("integer")}})),
        tool("get_notes", "List placed notes and correction settings. Times are timeline seconds.",
             properties(false, false), {"clipId"}),
        tool("get_original_f0", "Read original analyzed F0 as [timeline seconds, Hz or null].",
             properties(true, false), {"clipId"}),
        tool("get_corrected_f0", "Read effective F0 including corrections and global pitch shift.",
             properties(true, false), {"clipId"}),
        tool("get_reference", "List the selected ARA reference track, or read its F0 by clipId.",
             properties(true, false)),
        tool("get_time_handles", "Read manual time-grid handle IDs and their editor timeline positions.",
             properties(false, false), {"clipId"}),
        tool("get_cleanup_regions", "Read analyzed breath and sibilant regions and their existing gain.",
             properties(false, false), {"clipId"}),
        tool("get_inst", "Read metadata for the existing accompaniment track selected by trackId.",
             object({{"trackId", type("string")}, {"clipOffset", type("integer")}, {"limit", type("integer")}}), {"trackId"}),
        tool("check", "Measure tuning deviations and reference mismatches by placed note.",
             properties(false, true), {"clipId"})}}});
}

var callTool(const Catalog& catalog, const String& name, const var& args)
{
    if (name == "list_tracks" || name == "get_inst" || (name == "get_reference" && !args.getDynamicObject()->hasProperty("clipId"))) {
        const auto limit = integer(args, "limit", 100, 1, 200);
        auto trackOffset = integer(args, "trackOffset", 0, 0, 1000000);
        auto clipOffset = integer(args, "clipOffset", 0, 0, 1000000);
        const auto requested = args.getProperty("trackId", {}).toString();
        Array tracks, clips;
        bool moreClips = false, moreTracks = false, found = false;
        for (const auto& track : catalog.tracks) {
            if ((name == "get_inst" && track.id != requested) || (name == "get_reference" && !track.reference))
                continue;
            found = true;
            if (trackOffset > 0)
                --trackOffset;
            else if (tracks.size() < limit)
                tracks.add(describeTrack(track));
            else
                moreTracks = true;
        }
        if (name == "get_inst" && !found)
            throw std::invalid_argument("Unknown trackId; call list_tracks first");
        for (const auto& clip : catalog.clips) {
            if (name == "get_inst" && clip.trackId != requested)
                continue;
            if (name == "get_reference" && std::none_of(catalog.tracks.begin(), catalog.tracks.end(),
                    [&](const auto& track) { return track.reference && track.id == clip.trackId; }))
                continue;
            if (clipOffset > 0)
                --clipOffset;
            else if (clips.size() < limit)
                clips.add(describeClip(clip));
            else {
                moreClips = true;
                break;
            }
        }
        return object({{"mode", catalog.mode}, {"tracks", tracks}, {"clips", clips},
                       {"hasMoreTracks", moreTracks}, {"hasMoreClips", moreClips}});
    }

    const auto& clip = findClip(catalog, args);
    const auto range = requestedRange(args, clipRange(clip));
    if (name == "get_original_f0" || name == "get_corrected_f0" || name == "get_reference") {
        const auto kind = name == "get_reference" ? CurveKind::reference
            : name == "get_original_f0" ? CurveKind::original : CurveKind::corrected;
        if (kind == CurveKind::reference && std::none_of(catalog.tracks.begin(), catalog.tracks.end(),
                [&](const auto& track) { return track.reference && track.id == clip.trackId; }))
            throw std::invalid_argument("clipId does not belong to the selected ARA reference track");
        return readCurve(clip, range, integer(args, "frameHop", 5, 1, 10000),
                         integer(args, "limit", 400, 1, 1000), kind);
    }
    const auto offset = integer(args, "offset", 0, 0, 1000000);
    const auto limit = integer(args, "limit", 100, 1, 200);
    if (name == "get_notes")
        return listNotes(catalog, clip, range, offset, limit);
    if (name == "get_time_handles")
        return readTimeHandles(clip, intersect(range, clipRange(clip)), offset, limit);
    if (name == "get_cleanup_regions")
        return readCleanupRegions(clip, intersect(range, clipRange(clip)), offset, limit);
    if (name == "check")
        return check(catalog, clip, args, range, offset, limit);
    throw std::invalid_argument("Unknown tool");
}

} // namespace OpenTune::MCP
