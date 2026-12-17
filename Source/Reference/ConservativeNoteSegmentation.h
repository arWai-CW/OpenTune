#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace OpenTune::ConservativeNoteSegmentation {

inline std::vector<bool> findSplits(const std::vector<float>& f0, int start, int end,
                                    double secondsPerFrame, int gapFrames, float threshold)
{
    std::vector<bool> splits(static_cast<std::size_t>(end - start), false);
    if (!std::isfinite(threshold))
        return splits;

    const auto framesFor = [secondsPerFrame](double seconds) {
        return static_cast<int>(std::ceil(seconds / secondsPerFrame - 1e-9));
    };
    const int support = std::max(2, framesFor(0.060));
    const int minShortNote = std::max(3, framesFor(0.030));
    const int maxShortNote = std::max(minShortNote, framesFor(0.100));
    const double maxVibratoSlope = 4500.0 * secondsPerFrame;

    const auto voiced = [&](int i) { return f0[i] > 0.0f; };
    std::vector<double> cents(static_cast<std::size_t>(end - start));
    for (int i = start; i < end; ++i)
        if (voiced(i))
            cents[i - start] = 1200.0 * std::log2(static_cast<double>(f0[i]));
    const auto at = [&](int i) { return cents[i - start]; };

    const auto jumpAt = [&](int cut) {
        if (!voiced(cut - 2) || !voiced(cut - 1) || !voiced(cut) || !voiced(cut + 1))
            return 0.0;
        const double jump = at(cut) - at(cut - 1);
        const double slope = ((at(cut - 1) - at(cut - 2)) + (at(cut + 1) - at(cut))) * 0.5;
        const double innovation = jump - slope;
        return innovation * jump > 0.0 ? innovation : 0.0;
    };

    const auto reversesWithinFrame = [&](int cut, double jump) {
        if (support < 3)
            return false;
        const auto isReturn = [&](double adjacentHop, double outwardHop) {
            const double reversal = adjacentHop - outwardHop;
            return adjacentHop * jump < 0.0 && reversal * jump < 0.0
                && std::abs(reversal) >= std::abs(jump) * 0.6;
        };
        return (voiced(cut + 2) && isReturn(at(cut + 1) - at(cut), at(cut + 2) - at(cut + 1)))
            || (voiced(cut - 3) && isReturn(at(cut - 1) - at(cut - 2), at(cut - 2) - at(cut - 3)));
    };

    const auto fitsLine = [&](int first, int last, double intercept, double slope, double tolerance) {
        for (int i = first; i < last; ++i)
            if (!voiced(i) || std::abs(at(i) - (intercept + slope * (i - first))) > tolerance)
                return false;
        return true;
    };

    const auto glideAtSlope = [&](int edge, int remaining, int direction, double minSlope,
                                  bool requirePlateau) {
        const auto frameAt = [&](int offset) { return edge + direction * offset; };
        const auto pitchAt = [&](int offset) { return at(frameAt(offset)); };
        if (remaining < support + minShortNote)
            return 0;

        const int edgeSearch = framesFor(0.020);
        for (int begin = 0; begin <= edgeSearch; ++begin) {
            if (begin + 1 >= remaining || !voiced(frameAt(begin)) || !voiced(frameAt(begin + 1)))
                break;
            const double initial = pitchAt(begin + 1) - pitchAt(begin);
            if (std::abs(initial) <= minSlope)
                continue;
            const double sign = initial > 0.0 ? 1.0 : -1.0;
            int landing = begin + 1;
            while (landing + 1 < remaining && voiced(frameAt(landing + 1))
                   && sign * (pitchAt(landing + 1) - pitchAt(landing)) > minSlope)
                ++landing;
            if (landing < minShortNote || landing - begin < 2 || remaining - landing < support
                || sign * (pitchAt(landing) - pitchAt(begin)) < std::max(80.0f, threshold))
                continue;

            double clearance = std::numeric_limits<double>::infinity();
            double farthest = -std::numeric_limits<double>::infinity();
            int sustainFrames = 0;
            for (int i = landing; i < landing + support; ++i) {
                if (voiced(frameAt(i))) {
                    const double distance = sign * (pitchAt(i) - pitchAt(0));
                    clearance = std::min(clearance, distance);
                    farthest = std::max(farthest, distance);
                    ++sustainFrames;
                }
            }
            if (sustainFrames < std::max(2, support - gapFrames)
                || (requirePlateau && farthest - clearance > 30.0)
                || clearance < std::max(40.0, threshold * 0.5))
                continue;

            if (farthest - clearance <= 8.0)
                return landing;

            const int lookAheadEnd = std::min(remaining - 2, landing + framesFor(0.250));
            bool returnsToEdge = false;
            for (int i = landing + support; i < lookAheadEnd; ++i) {
                const int cut = std::max(frameAt(i), frameAt(i - 1));
                if (std::abs(jumpAt(cut)) >= std::max(45.0f, threshold))
                    break;
                if (voiced(frameAt(i)) && sign * (pitchAt(i) - pitchAt(0)) <= 20.0) {
                    returnsToEdge = true;
                    break;
                }
            }
            if (!returnsToEdge)
                return landing;
        }
        return 0;
    };

    const auto edgeGlide = [&](int edge, int remaining, int direction) {
        const int steep = glideAtSlope(edge, remaining, direction, maxVibratoSlope, false);
        return steep != 0 ? steep : glideAtSlope(edge, remaining, direction, 1800.0 * secondsPerFrame, true);
    };

    std::vector<double> left, right;
    const auto collect = [&](std::vector<double>& values, int first, int last) {
        values.clear();
        for (int i = first; i < last; ++i)
            if (voiced(i))
                values.push_back(at(i));
        std::sort(values.begin(), values.end());
    };

    const auto fitAtCut = [&](int first, int last, int cut) {
        double sx = 0.0, sy = 0.0, sxy = 0.0, sxx = 0.0;
        int n = 0;
        for (int i = first; i < last; ++i) {
            if (!voiced(i))
                continue;
            const double x = i - cut + 0.5;
            sx += x;
            sy += at(i);
            sxy += x * at(i);
            sxx += x * x;
            ++n;
        }
        const double slope = (n * sxy - sx * sy) / (n * sxx - sx * sx);
        const double intercept = (sy - slope * sx) / n;
        for (int i = first; i < last; ++i)
            if (voiced(i) && std::abs(at(i) - (intercept + slope * (i - cut + 0.5))) > 35.0)
                return std::numeric_limits<double>::quiet_NaN();
        return intercept;
    };

    const auto findSustainedSplits = [&](int first, int last) {
        for (int cut = first + support; cut + support <= last; ++cut) {
            if (cut - first < support || !voiced(cut))
                continue;
            collect(left, cut - support, cut);
            collect(right, cut, cut + support);
            const auto required = static_cast<std::size_t>(std::max(2, support - gapFrames));
            if (left.size() < required || right.size() < required)
                continue;

            const double delta = std::abs(left[left.size() / 2] - right[right.size() / 2]);
            const double spread = std::min(40.0, delta * 0.5);
            bool split = delta > 0.0 && delta >= threshold
                && left.back() - left.front() <= spread && right.back() - right.front() <= spread;
            if (!split) {
                const double jump = jumpAt(cut);
                if (std::abs(jump) >= std::max(15.0, threshold * 0.7) && !reversesWithinFrame(cut, jump)) {
                    const double shift = fitAtCut(cut, cut + support, cut)
                                       - fitAtCut(cut - support, cut, cut);
                    split = shift * jump > 0.0
                        && std::max(std::abs(shift), std::abs(jump)) >= threshold;
                }
            }
            if (split) {
                splits[cut - start] = true;
                first = cut;
            }
        }
    };

    for (int i = start; i < end;) {
        if (!voiced(i)) {
            ++i;
            continue;
        }
        int first = i;
        int last = ++i;
        for (; i < end; ++i) {
            if (voiced(i))
                last = i + 1;
            else if (i - last >= gapFrames)
                break;
        }

        if (const int onset = edgeGlide(first, last - first, 1)) {
            first += onset;
            splits[first - start] = true;
        }
        if (const int release = edgeGlide(last - 1, last - first, -1)) {
            last -= release;
            splits[last - start] = true;
        }

        for (int enter = first + 2; enter + minShortNote + 1 < last; ++enter) {
            const double entry = jumpAt(enter);
            if (std::abs(entry) < std::max(35.0f, threshold))
                continue;
            const double approachSlope = at(enter - 1) - at(enter - 2);
            for (int exit = enter + minShortNote; exit - enter <= maxShortNote && exit + 1 < last; ++exit) {
                const double departure = jumpAt(exit);
                if (std::abs(departure) < std::max(35.0f, threshold)
                    || (entry * departure < 0.0
                        && std::abs(entry + departure) > std::max(35.0, std::abs(entry) * 0.35)))
                    continue;

                const double plateauSlope = (at(exit - 1) - at(enter)) / (exit - enter - 1);
                const double resumeSlope = at(exit + 1) - at(exit);
                if (std::abs(plateauSlope) > std::max(15.0, maxVibratoSlope)
                    || std::abs(approachSlope) > std::max(15.0, maxVibratoSlope)
                    || std::abs(resumeSlope) > std::max(15.0, maxVibratoSlope)
                    || !fitsLine(enter, exit, at(enter), plateauSlope, 25.0))
                    continue;

                findSustainedSplits(first, enter);
                splits[enter - start] = true;
                splits[exit - start] = true;
                first = exit;
                enter = exit - 1;
                break;
            }
        }
        findSustainedSplits(first, last);
    }
    return splits;
}

} // namespace OpenTune::ConservativeNoteSegmentation
