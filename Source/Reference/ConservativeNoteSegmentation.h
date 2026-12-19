#pragma once

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace OpenTune::ConservativeNoteSegmentation {

inline std::vector<bool> findSplits(const std::vector<float>& f0, const std::vector<float>& energy,
                                    int start, int end,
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
        const double beforeSlope = at(cut - 1) - at(cut - 2);
        const double afterSlope = at(cut + 1) - at(cut);
        const double across = at(cut + 1) - at(cut - 1);
        const double returnTolerance = std::abs(jump) * 0.25;
        return (afterSlope * jump < 0.0 && std::abs(across - 2.0 * beforeSlope) <= returnTolerance)
            || (beforeSlope * jump < 0.0
                && std::abs(at(cut) - at(cut - 2) - 2.0 * afterSlope) <= returnTolerance);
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

    const auto findRampSplits = [&](int first, int last) {
        const int flank = std::max(3, framesFor(0.050));
        const int maxRamp = framesFor(0.110);
        const auto stable = [&](int a, int b) {
            double lo = at(a), hi = lo;
            for (int i = a; i < b; ++i) {
                if (!voiced(i))
                    return std::numeric_limits<double>::quiet_NaN();
                lo = std::min(lo, at(i));
                hi = std::max(hi, at(i));
            }
            return hi - lo <= 45.0 ? (lo + hi) * 0.5
                                    : std::numeric_limits<double>::quiet_NaN();
        };
        for (int a = first + flank; a + flank + 2 <= last; ++a) {
            const double leftPitch = stable(a - flank, a);
            if (!std::isfinite(leftPitch))
                continue;
            for (int b = a + 2; b <= std::min(last - flank, a + maxRamp); ++b) {
                const double rightPitch = stable(b, b + flank);
                const double delta = rightPitch - leftPitch;
                if (!std::isfinite(delta) || std::abs(delta) < std::max(125.0, 1.1 * threshold))
                    continue;
                const double direction = delta > 0.0 ? 1.0 : -1.0;
                const double midpoint = leftPitch + delta * 0.5;
                const double movement = direction * (at(b) - at(a - 1));
                if (movement < std::abs(delta) * 0.65)
                    continue;
                const double flankDrift = std::min(direction * (at(a - 1) - at(a - flank)),
                                                   direction * (at(b + flank - 1) - at(b)));
                if (flankDrift / (flank - 1) >= 0.6 * movement / (b - a + 1))
                    continue;
                bool transition = true;
                int cut = b;
                for (int i = a; i <= b; ++i) {
                    if (!voiced(i) || direction * (at(i) - at(i - 1)) < -12.0)
                        transition = false;
                    if (cut == b && direction * (at(i) - midpoint) >= 0)
                        cut = i;
                }
                const auto returns = [&](int anchor, int limit, int step, double sign) {
                    for (int i = anchor; (limit - i) * step > 0; i += step)
                        if (voiced(i) && sign * (at(i) - midpoint) < 0)
                            return true;
                    return false;
                };
                const int lookAhead = framesFor(0.140);
                if (!transition
                    || returns(b + flank, std::min(last, b + lookAhead), 1, direction)
                    || returns(a - flank - 1, std::max(first - 1, a - lookAhead), -1, -direction))
                    continue;
                splits[cut - start] = true;
                a = cut + flank - 1;
                break;
            }
        }
    };

    const auto findEnergySplits = [&](int first, int last) {
        const int flank = framesFor(0.080);
        const int dipRadius = framesFor(0.025);
        const int reattack = framesFor(0.050);
        const int minVibratoPeriod = framesFor(0.140);
        const int maxVibratoPeriod = framesFor(0.250);
        const auto repeatsJump = [&](int cut, double jump) {
            for (int period = minVibratoPeriod; period <= maxVibratoPeriod; ++period) {
                for (const int other : {cut - period, cut + period}) {
                    if (other < first + 2 || other >= last - 1
                        || jumpAt(other) * jump < jump * jump * 0.5)
                        continue;
                    bool matches = true;
                    for (int i = -2; i <= 1; ++i)
                        if (std::abs(at(cut + i) - at(other + i)) > 25.0)
                            matches = false;
                    if (matches)
                        return true;
                }
            }
            return false;
        };
        for (int dip = first + flank; dip + flank < last; ++dip) {
            const double low = energy[dip];
            if (low <= 0.0 || !voiced(dip))
                continue;
            bool isTrough = true;
            for (int i = dip - dipRadius; i <= dip + dipRadius; ++i)
                if (energy[i] < low || (energy[i] == low && i < dip))
                    isTrough = false;
            if (!isTrough)
                continue;
            double left = 0.0, right = 0.0;
            for (int d = dipRadius; d <= flank; ++d) {
                left += energy[dip - d];
                right += energy[dip + d];
            }
            const double level = std::min(left, right) / (flank - dipRadius + 1);
            if (level < std::max(0.015, low * 3.16))
                continue;
            double minPitch = at(dip), maxPitch = at(dip), innovation = 0.0;
            for (int i = dip - flank; i <= dip + flank; ++i) {
                if (voiced(i)) {
                    minPitch = std::min(minPitch, at(i));
                    maxPitch = std::max(maxPitch, at(i));
                }
            }
            int attack = dip + 1;
            for (; attack <= dip + reattack && voiced(attack); ++attack) {
                if (energy[attack] >= level * 0.66)
                    break;
            }
            if (attack > dip + reattack || !voiced(attack))
                continue;
            if (maxPitch - minPitch > 45.0) {
                for (int i = std::max(first + 2, dip); i <= std::min(last - 2, attack); ++i)
                    innovation = std::max(innovation, std::abs(jumpAt(i)));
                if (innovation < 25.0) {
                    const double lateJump = attack + 1 < last - 1 ? jumpAt(attack + 1) : 0.0;
                    if (std::abs(lateJump) < 25.0 || repeatsJump(attack + 1, lateJump))
                        continue;
                }
            }
            splits[attack - start] = true;
            dip = attack + flank - 1;
        }
    };

    const auto findSustainedSplits = [&](int first, int last) {
        const int before = first;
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
        const auto withinRemainingNotes = [&](const auto& detect) {
            int noteStart = before;
            for (int cut = before + 1; cut < last; ++cut) {
                if (splits[cut - start]) {
                    detect(noteStart, cut);
                    noteStart = cut;
                }
            }
            detect(noteStart, last);
        };
        withinRemainingNotes(findRampSplits);
        if (energy.size() == f0.size())
            withinRemainingNotes(findEnergySplits);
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
