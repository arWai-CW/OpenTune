#include "VocalAlignmentFeatures.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace OpenTune {
namespace {

constexpr double hop = 0.01;
constexpr int maxShift = 35;
constexpr int stride = 2 * maxShift + 1;
constexpr float unreachable = std::numeric_limits<float>::infinity();
// 長重疊區間切成分析視窗；視窗間保留重疊帶以便縫合 landmark。
constexpr double analysisWindowSeconds = maximumVocalAnalysisSeconds;
constexpr double windowBlendSeconds = 2.0;
constexpr double mergeToleranceSeconds = 0.03;
constexpr int phraseFrames = 600;

struct Frame
{
    float level = 0.0f;
    float balance = 0.0f;
    float edge = 0.0f;
    float flux = 0.0f;
};

std::vector<Frame> extract(const VocalAlignmentInput& input, double start, int count)
{
    const double rate = input.sampleRate;
    const int samples = input.audio.getNumSamples();
    const int channels = input.audio.getNumChannels();
    if (!(rate >= 1000.0 && rate <= 768000.0) || samples == 0 || channels == 0)
        return {};
    const auto sampleAt = [&](double time) {
        const auto source = input.grid.tauInverse(input.placement.projectTimelineTimeToContent(time));
        return static_cast<int>(std::clamp(std::round(rate * source), 0.0, static_cast<double>(samples)));
    };

    std::vector<Frame> frames(static_cast<size_t>(count));
    std::vector<double> high(frames.size()), lowPass(static_cast<size_t>(channels));
    const auto decay = std::exp(-2.0 * 3.141592653589793 * 1400.0 / rate);
    int first = sampleAt(start);
    float peak = 0.0f;
    double highPeak = 0.0;
    for (int i = 0; i < count; ++i) {
        const int end = sampleAt(start + (i + 1) * hop);
        if (end <= first)
            continue;
        double total = 0.0, upper = 0.0;
        for (int ch = 0; ch < channels; ++ch) {
            const auto* data = input.audio.getReadPointer(ch);
            auto& lp = lowPass[static_cast<size_t>(ch)];
            for (int sample = first; sample < end; ++sample) {
                const double value = data[sample];
                lp = decay * lp + (1.0 - decay) * value;
                total += value * value;
                upper += (value - lp) * (value - lp);
            }
        }
        const auto index = static_cast<size_t>(i);
        const double scale = static_cast<double>(end - first) * channels;
        frames[index].level = static_cast<float>(std::sqrt(total / scale));
        frames[index].balance = static_cast<float>(std::sqrt(upper / std::max(total, 1e-12)));
        high[index] = std::sqrt(upper / scale);
        peak = std::max(peak, frames[index].level);
        highPeak = std::max(highPeak, high[index]);
        first = end;
    }
    if (peak < 0.0001f)
        return {};
    for (size_t i = 0; i < frames.size(); ++i) {
        auto& frame = frames[i];
        frame.level = std::max(0.0f, 1.0f + std::log10(std::max(1e-5f, frame.level / peak)) / 2.0f);
        high[i] = std::log1p(20.0 * high[i] / std::max(highPeak, 1e-8)) / std::log(21.0);
    }
    for (size_t i = 0; i < frames.size(); ++i) {
        const auto left = i > 1 ? i - 2 : 0;
        const auto right = std::min(i + 2, frames.size() - 1);
        frames[i].edge = frames[right].level - frames[left].level;
        frames[i].flux = static_cast<float>(std::max(0.0, high[right] - high[left]));
    }
    return frames;
}

float distance(const Frame& a, const Frame& b)
{
    const auto activity = std::min(a.level, b.level);
    return 0.9f * std::abs(a.level - b.level)
        + 0.55f * std::abs(a.edge - b.edge)
        + 0.23f * std::abs(a.flux - b.flux)
        + 0.8f * activity * std::abs(a.balance - b.balance);
}

struct Evidence
{
    double cost = 0.0;
    double active = 0.0;
    double shared = 0.0;

    void add(const Frame& a, const Frame& b)
    {
        cost += distance(a, b);
        active += std::max(a.level, b.level);
        shared += std::min(a.level, b.level);
    }

    double score() const { return cost / std::max(active, 1.0); }
};

std::vector<int> syllableStarts(const std::vector<Frame>& frames)
{
    std::vector<int> starts;
    for (int i = 4; i < static_cast<int>(frames.size()); ++i) {
        const auto frame = static_cast<size_t>(i);
        if (frames[frame].level >= 0.24f
            && frames[frame - 1].level < 0.24f
            && frames[frame - 4].level < 0.12f)
            starts.push_back(i);
    }
    return starts;
}

double syllablePhaseScore(const std::vector<Frame>& a, const std::vector<Frame>& b,
                          const std::vector<int>& target, const std::vector<int>& guide, int offset)
{
    int count = 0;
    Evidence evidence;
    auto next = guide.begin();
    for (const auto onset : target) {
        const int time = onset + offset;
        next = std::lower_bound(next, guide.end(), time - 4);
        if (next != guide.end() && *next <= time + 4) {
            auto match = next;
            for (auto other = next + 1; other != guide.end() && *other <= time + 4; ++other)
                if (std::abs(*other - time) < std::abs(*match - time))
                    match = other;
            for (int i = -2; i < 14 && onset + i < static_cast<int>(a.size())
                 && *match + i < static_cast<int>(b.size()); ++i)
                evidence.add(a[static_cast<size_t>(onset + i)], b[static_cast<size_t>(*match + i)]);
            next = match;
            ++next;
            ++count;
        }
    }
    return count >= 3 && static_cast<size_t>(count) * 5 >= 3 * std::min(target.size(), guide.size())
        ? evidence.score() : unreachable;
}

std::vector<int> trace(const std::vector<Frame>& a, const std::vector<Frame>& b, int offset)
{
    const int n = static_cast<int>(a.size());
    std::vector<unsigned char> steps(a.size() * stride);
    std::array<std::array<float, stride>, 3> rows;
    for (auto& row : rows)
        row.fill(unreachable);
    const auto idx = [](int i, int j) { return j - i + maxShift; };
    const auto featureCost = [&](int i, int j) { return distance(a[static_cast<size_t>(i)], b[static_cast<size_t>(j)]); };
    for (int i = 0; i < n; ++i) {
        auto& row = rows[static_cast<size_t>(i % 3)];
        row.fill(unreachable);
        const int width = 28;
        const int center = std::clamp(offset, -std::min(i, n - 1 - i), std::min(i, n - 1 - i));
        for (int j = std::max({0, i - maxShift, i + center - width});
             j <= std::min({n - 1, i + maxShift, i + center + width}); ++j) {
            const auto column = static_cast<size_t>(idx(i, j));
            if (i == 0 && j == 0) {
                row[column] = featureCost(0, 0);
                continue;
            }
            float best = unreachable;
            unsigned char step = 0;
            const auto consider = [&](int di, int dj, unsigned char kind, float extra) {
                const int col = idx(i - di, j - dj);
                if (i < di || j < dj || col < 0 || col >= stride)
                    return;
                const auto cost = rows[static_cast<size_t>((i - di) % 3)][static_cast<size_t>(col)] + extra;
                if (cost < best) {
                    best = cost;
                    step = kind;
                }
            };
            consider(1, 1, 1, 0.0f);
            if (j >= 2)
                consider(1, 2, 2, 0.035f + 0.5f * featureCost(i, j - 1));
            if (i >= 2)
                consider(2, 1, 3, 0.035f + 0.5f * featureCost(i - 1, j));
            row[column] = best + featureCost(i, j)
                + 0.001f * static_cast<float>(std::abs(j - i - center));
            steps[static_cast<size_t>(i) * stride + column] = step;
        }
    }
    std::vector<int> guideAt(a.size());
    int i = n - 1, j = n - 1;
    while (i > 0 || j > 0) {
        guideAt[static_cast<size_t>(i)] = j;
        switch (steps[static_cast<size_t>(i) * stride + static_cast<size_t>(idx(i, j))]) {
            case 1: --i; --j; break;
            case 2: --i; j -= 2; break;
            case 3: guideAt[static_cast<size_t>(i - 1)] = j; i -= 2; --j; break;
            default: return {};
        }
    }
    return guideAt;
}

float salience(const Frame& frame)
{
    return std::max(std::abs(frame.edge), 0.7f * frame.flux);
}

struct WindowedLandmark
{
    TimingOnset target;
    std::optional<double> referenceTimelineSeconds;
    float score = 0.0f;
};

struct WindowResult
{
    std::vector<WindowedLandmark> landmarks;
    const char* rejection = nullptr;
    bool weakSharedPhrase = false;
};

// 分析一個長度不超過 analysisWindowSeconds 的視窗；landmark 的 target 時間是
// 來源音訊秒數、reference 時間是絕對時間軸秒數，與整段重疊分析一致。
WindowResult analyzeWindow(const VocalAlignmentInput& target, const VocalAlignmentInput& guide,
                           double windowBegin, int count)
{
    WindowResult window;
    const auto reject = [&](const char* reason) {
        window.rejection = reason;
        return window;
    };
    const auto a = extract(target, windowBegin, count);
    const auto b = extract(guide, windowBegin, count);
    if (a.empty() || b.empty())
        return reject("no usable vocal energy in the overlap");

    std::array<double, stride> scores{};
    for (int offset = -maxShift; offset <= maxShift; ++offset) {
        Evidence evidence;
        for (int i = 0; i < count; ++i) {
            const int j = i + offset;
            if (j >= 0 && j < count)
                evidence.add(a[static_cast<size_t>(i)], b[static_cast<size_t>(j)]);
            else
                evidence.add(a[static_cast<size_t>(i)], {});
        }
        scores[static_cast<size_t>(offset + maxShift)] =
            evidence.shared >= 8.0 ? evidence.score() : unreachable;
    }
    const auto best = std::min_element(scores.begin(), scores.end());
    const int offset = static_cast<int>(best - scores.begin()) - maxShift;
    if (*best > 0.71) {
        window.weakSharedPhrase = std::isfinite(*best);
        return reject("no plausible shared vocal phrase");
    }
    const auto targetStarts = syllableStarts(a);
    const auto guideStarts = syllableStarts(b);
    const auto phase = syllablePhaseScore(a, b, targetStarts, guideStarts, offset);
    if (std::abs(offset) > 1 && phase <= 0.25) {
        for (int alternative = -maxShift; alternative <= maxShift; ++alternative) {
            if (std::abs(alternative - offset) >= 13
                && syllablePhaseScore(a, b, targetStarts, guideStarts, alternative) <= phase + 0.055)
                return reject("ambiguous syllable matches");
        }
    }

    const auto path = trace(a, b, offset);
    if (path.empty())
        return reject("no monotone vocal match");
    const double begin = windowBegin;
    Evidence evidence;
    for (size_t i = 0; i < path.size(); ++i)
        evidence.add(a[i], b[static_cast<size_t>(path[i])]);
    if (evidence.shared < 8.0 || evidence.shared < 0.58 * evidence.active || evidence.score() > 0.33) {
        window.weakSharedPhrase = true;
        return reject("no reliable shared vocal phrase");
    }

    struct Candidate { int frame; int guide; float score; };
    std::vector<Candidate> candidates;
    for (int i = 3; i + 3 < count; ++i) {
        const auto& frame = a[static_cast<size_t>(i)];
        const auto strength = salience(frame);
        if (strength < 0.065f)
            continue;
        bool peak = true;
        for (int neighbor = i - 3; neighbor <= i + 3; ++neighbor)
            if (salience(a[static_cast<size_t>(neighbor)]) > strength
                || (neighbor < i && salience(a[static_cast<size_t>(neighbor)]) == strength))
                peak = false;
        if (!peak)
            continue;
        int match = -1;
        float matchScore = 0.0f;
        const int mapped = path[static_cast<size_t>(i)];
        for (int j = std::max({2, mapped - 3, i - maxShift}); j <= std::min({count - 3, mapped + 3, i + maxShift}); ++j) {
            const auto& candidate = b[static_cast<size_t>(j)];
            if (candidate.edge * frame.edge < 0.0f || salience(candidate) < 0.055f)
                continue;
            const auto score = std::min(strength, salience(candidate))
                - 0.25f * distance(frame, candidate) - 0.008f * static_cast<float>(std::abs(mapped - j));
            if (score > matchScore) {
                match = j;
                matchScore = score;
            }
        }
        if (match >= 0)
            candidates.push_back({i, match, matchScore});
    }

    std::vector<int> unmatchedStarts;
    for (const auto onset : targetStarts) {
        const int mapped = path[static_cast<size_t>(onset)];
        const auto guideOnset = std::lower_bound(guideStarts.begin(), guideStarts.end(), mapped - 6);
        if (guideOnset != guideStarts.end() && *guideOnset <= mapped + 6)
            continue;
        const auto nearby = std::lower_bound(candidates.begin(), candidates.end(), onset - 6,
            [](const auto& candidate, int time) { return candidate.frame < time; });
        const auto after = std::upper_bound(nearby, candidates.end(), onset + 6,
            [](int time, const auto& candidate) { return time < candidate.frame; });
        const bool matchedAttack = std::any_of(nearby, after, [&](const auto& candidate) {
            return a[static_cast<size_t>(candidate.frame)].edge > 0.0f
                && b[static_cast<size_t>(candidate.guide)].edge > 0.0f;
        });
        if (!matchedAttack)
            unmatchedStarts.push_back(onset);
    }
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const auto& candidate) {
        const auto unmatched = std::lower_bound(unmatchedStarts.begin(), unmatchedStarts.end(), candidate.frame - 6);
        return unmatched != unmatchedStarts.end() && *unmatched <= candidate.frame + 6;
    }), candidates.end());
    if (candidates.size() < 2 || candidates.back().frame - candidates.front().frame < 18)
        return reject("too few distinctive vocal transitions");
    std::stable_sort(candidates.begin(), candidates.end(),
        [](const auto& lhs, const auto& rhs) { return lhs.score > rhs.score; });
    std::vector<Candidate> sparse;
    const auto sourceAt = [&](int frame) {
        return target.grid.tauInverse(target.placement.projectTimelineTimeToContent(
            begin + (frame + 0.5) * hop));
    };
    for (const auto& candidate : candidates) {
        const auto position = std::lower_bound(sparse.begin(), sparse.end(), candidate.frame,
            [](const auto& item, int frame) { return item.frame < frame; });
        const auto separates = [&](const auto& left, const auto& right) {
            return right.guide - left.guide >= 4
                && TimeGridSnapshot::hasMinimumSourceSpacing(sourceAt(left.frame), sourceAt(right.frame));
        };
        if ((position == sparse.begin() || separates(*(position - 1), candidate))
            && (position == sparse.end() || separates(candidate, *position)))
            sparse.insert(position, candidate);
    }
    for (const auto& candidate : sparse)
        window.landmarks.push_back({{sourceAt(candidate.frame), a[static_cast<size_t>(candidate.frame)].balance > 0.42f},
            begin + (candidate.guide + 0.5) * hop, candidate.score});
    for (const auto onset : unmatchedStarts)
        window.landmarks.push_back({{sourceAt(onset), false}, std::nullopt, 0.0f});
    return window;
}

} // namespace

TimingCorrespondences analyzeVocalAlignment(const VocalAlignmentInput& target,
                                           const VocalAlignmentInput& guide)
{
    TimingCorrespondences result;
    const auto reject = [&](const char* reason) {
        result.rejection = reason;
        return result;
    };
    if (target.grid.empty() || guide.grid.empty() || !target.placement.isValid() || !guide.placement.isValid())
        return reject("invalid timing grid or placement");
    result.overlap = {std::max(target.placement.timelineStartSeconds, guide.placement.timelineStartSeconds),
        std::min(target.placement.timelineEndSeconds(), guide.placement.timelineEndSeconds())};
    const auto length = result.overlap.end - result.overlap.begin;
    if (!(length >= minimumTimingOverlapSeconds))
        return reject("overlap is outside the timing analysis limits");

    // 長重疊分段分析：每個視窗獨立跑 DTW，無聲或不可靠的片段直接跳過，
    // landmark 在視窗間的重疊帶會重複，縫合時以 30ms 容差去重。
    std::vector<std::pair<double, int>> windows;
    for (double begin = result.overlap.begin; begin + minimumTimingOverlapSeconds <= result.overlap.end;) {
        double end = std::min(begin + analysisWindowSeconds, result.overlap.end);
        if (!windows.empty() && end - windows.back().first < analysisWindowSeconds + minimumTimingOverlapSeconds)
            windows.back().second = static_cast<int>((end - windows.back().first) / hop);
        else
            windows.emplace_back(begin, static_cast<int>((end - begin) / hop));
        if (end >= result.overlap.end)
            break;
        begin = end - windowBlendSeconds;
    }

    std::vector<WindowedLandmark> matched;
    std::vector<WindowedLandmark> unmatched;
    std::vector<TimingOnset> phraseBoundaries;
    std::vector<std::pair<double, int>> weakWindows;
    size_t silent = 0;
    const char* failure = nullptr;
    const auto mergeLandmarks = [&](const WindowResult& window) {
        for (const auto& landmark : window.landmarks) {
            auto& store = landmark.referenceTimelineSeconds ? matched : unmatched;
            const auto existing = std::find_if(store.begin(), store.end(), [&](const auto& other) {
                return std::abs(other.target.sourceSeconds - landmark.target.sourceSeconds) < mergeToleranceSeconds;
            });
            if (existing == store.end())
                store.push_back(landmark);
            else if (landmark.score > existing->score)
                *existing = landmark;
        }
    };
    for (const auto& [begin, count] : windows) {
        auto window = analyzeWindow(target, guide, begin, count);
        if (window.rejection != nullptr) {
            const bool quiet = juce::String(window.rejection).contains("vocal energy");
            if (quiet)
                ++silent;
            else if (failure == nullptr)
                failure = window.rejection;
            if (window.weakSharedPhrase && count > phraseFrames)
                weakWindows.emplace_back(begin, count);
            continue;
        }
        mergeLandmarks(window);
    }

    // Keep a successful full pass. Otherwise look for local matches without moving audio between them.
    if (matched.empty()) {
        const auto keepCrossingStretch = [&](double timeline, bool start) {
            const double output = target.placement.projectTimelineTimeToContent(timeline);
            const auto& handles = target.grid.handles();
            const auto right = std::lower_bound(handles.begin(), handles.end(), output,
                [](const auto& handle, double time) { return handle.output_seconds < time; });
            constexpr double epsilon = 1.0e-9;
            if (right == handles.begin() || right == handles.end() || right->output_seconds - output <= epsilon)
                return timeline;
            const auto left = right - 1;
            if (output - left->output_seconds <= epsilon
                || (left->source_seconds == left->output_seconds && right->source_seconds == right->output_seconds))
                return timeline;
            return target.placement.projectContentTimeToTimeline((start ? right : left)->output_seconds);
        };
        const auto lockBoundary = [&](double timeline) {
            const auto source = target.grid.tauInverse(target.placement.projectTimelineTimeToContent(timeline));
            phraseBoundaries.push_back({source, false});
        };
        std::vector<TimingOutputRange> acceptedRanges;
        double coveredUntil = result.overlap.begin;
        for (const auto& [begin, count] : weakWindows) {
            const int first = static_cast<int>(std::round((std::max(begin, coveredUntil) - begin) / hop));
            for (int i = first; i < count; i += phraseFrames / 2) {
                const int size = std::min(phraseFrames, count - i);
                if (size * hop < minimumTimingOverlapSeconds)
                    break;
                const double phraseBegin = begin + i * hop;
                const double phraseEnd = begin + (i + size) * hop;
                auto phrase = analyzeWindow(target, guide, phraseBegin, size);
                coveredUntil = phraseEnd;
                const double safeBegin = keepCrossingStretch(phraseBegin, true);
                const double safeEnd = keepCrossingStretch(phraseEnd, false);
                if (phrase.rejection == nullptr && safeBegin < safeEnd) {
                    phrase.landmarks.erase(std::remove_if(phrase.landmarks.begin(), phrase.landmarks.end(),
                        [&](const auto& landmark) {
                            const double time = target.placement.projectContentTimeToTimeline(
                                target.grid.tauForward(landmark.target.sourceSeconds));
                            const double reference = landmark.referenceTimelineSeconds.value_or(time);
                            return time <= safeBegin || time >= safeEnd || reference <= safeBegin || reference >= safeEnd;
                        }), phrase.landmarks.end());
                    if (std::any_of(phrase.landmarks.begin(), phrase.landmarks.end(),
                                    [](const auto& landmark) { return landmark.referenceTimelineSeconds.has_value(); })) {
                        mergeLandmarks(phrase);
                        if (!acceptedRanges.empty() && safeBegin <= acceptedRanges.back().end)
                            acceptedRanges.back().end = std::max(acceptedRanges.back().end, safeEnd);
                        else
                            acceptedRanges.push_back({safeBegin, safeEnd});
                    }
                }
            }
        }
        for (const auto& range : acceptedRanges) {
            lockBoundary(range.begin);
            lockBoundary(range.end);
        }
    }

    // 對齊前先剔除孤立的 landmark：真正的人聲時差在樂句內是連貫的，
    // 相鄰音節間隱含的時間縮放比例應該接近 1:1；分析噪聲的錯配則是零星、
    // 比例極端的。附近沒有其他 landmark 可比對時保留原樣。
    const auto referenceAt = [&](const WindowedLandmark& landmark) {
        return *landmark.referenceTimelineSeconds;
    };
    for (size_t i = 0; i < matched.size();) {
        const auto& landmark = matched[i];
        bool supported = false, crowded = false;
        for (size_t j = 0; j < matched.size(); ++j) {
            if (j == i)
                continue;
            const auto& other = matched[j];
            const double spacing = other.target.sourceSeconds - landmark.target.sourceSeconds;
            if (std::abs(spacing) > 1.5)
                continue;
            crowded = true;
            if (std::abs(spacing) < 0.02)
                continue;
            const double referenceSpacing = referenceAt(other) - referenceAt(landmark);
            // spacing 與 referenceSpacing 同號時比例為正（單調映射），
            // 用比例比較避免負間距翻轉邊界。
            const double ratio = referenceSpacing / spacing;
            if (ratio > 0.5 && ratio < 2.0)
                supported = true;
        }
        if (crowded && !supported)
            matched.erase(matched.begin() + static_cast<long>(i));
        else
            ++i;
    }

    std::sort(matched.begin(), matched.end(), [](const auto& a, const auto& b) {
        return a.target.sourceSeconds < b.target.sourceSeconds;
    });
    const size_t transitions = matched.size();
    const double span = transitions >= 2
        ? matched.back().target.sourceSeconds - matched.front().target.sourceSeconds
        : 0.0;
    if (transitions < 2 || span < 0.18)
        return reject(silent == windows.size() ? "no usable vocal energy in the overlap"
            : failure != nullptr ? failure : "too few distinctive vocal transitions");

    for (const auto& landmark : matched)
        result.landmarks.push_back({landmark.target, landmark.referenceTimelineSeconds});
    for (const auto& landmark : unmatched) {
        const bool matchedInAnotherPhrase = !phraseBoundaries.empty()
            && std::any_of(matched.begin(), matched.end(), [&](const auto& match) {
                return std::abs(match.target.sourceSeconds - landmark.target.sourceSeconds) < mergeToleranceSeconds;
            });
        if (!matchedInAnotherPhrase)
            result.landmarks.push_back({landmark.target, std::nullopt});
    }
    for (const auto& boundary : phraseBoundaries)
        result.landmarks.push_back({boundary, std::nullopt});
    std::sort(result.landmarks.begin(), result.landmarks.end(),
        [](const auto& left, const auto& right) { return left.target.sourceSeconds < right.target.sourceSeconds; });

    return result;
}

} // namespace OpenTune
