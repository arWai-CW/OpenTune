#include "Utils/ProjectPersistence.h"
#include "Utils/TimeGrid.h"

#include <cstdio>
#include <limits>

int main()
{
    const OpenTune::ProjectPersistence persistence;
    OpenTune::ProjectSnapshot snapshot;
    auto& entry = snapshot.contents.emplace_back();
    entry.contentKey = {OpenTune::DomainKind::StandaloneClip, 1, 0};
    auto& correction = entry.correctionSegments.emplace_back();
    correction.startFrame = 3;
    correction.endFrame = 5;
    correction.f0Data = {220.0f, 221.0f};
    entry.notes.resize(2);
    entry.notes[0].pitch = entry.notes[1].pitch = 220.0f;
    entry.notes[0].endTime = entry.notes[1].startTime = 0.2;
    entry.notes[1].endTime = 0.4;
    entry.notes[0].outgoingTransitionSeconds = 0.0;
    entry.notes[0].flexTuneCents = 75.0f;
    entry.notes[0].humanize = 0.375f;

    auto tree = persistence.toValueTree(snapshot);
    auto content = tree.getChildWithName("Contents").getChild(0);
    content.removeProperty("pitchOriginSeconds", nullptr);
    content.removeProperty("f0OriginSeconds", nullptr);
    content.removeProperty("formantSemitones", nullptr);
    const auto oldProject = persistence.fromValueTree(tree);
    if (!oldProject || oldProject.value().contents.size() != 1
        || oldProject.value().contents.front().pitchOriginSeconds != 0.0)
    {
        std::fputs("FAIL: project without an F0 origin no longer loads\n", stderr);
        return 1;
    }

    content.setProperty("f0OriginSeconds", std::numeric_limits<double>::infinity(), nullptr);
    const auto invalidOrigin = persistence.fromValueTree(tree);
    if (!invalidOrigin || invalidOrigin.value().contents.front().pitchOriginSeconds != 0.0)
    {
        std::fputs("FAIL: a non-finite project F0 origin was not ignored\n", stderr);
        return 1;
    }

    constexpr double origin = -0.003125;
    content.setProperty("f0OriginSeconds", origin, nullptr);
    const auto loaded = persistence.fromValueTree(tree);
    if (!loaded)
        return 1;

    juce::TemporaryFile file(".otproj");
    auto withAnchors = loaded.value();
    withAnchors.contents.front().pitchShiftSettings.formantSemitones = -3;
    using OpenTune::VocalCleanup::Kind;
    withAnchors.contents.front().vocalCleanup = {{0.075, 0.15, Kind::Breath, -12.5f, 0.001, 0.002},
                                                 {0.16, 0.19, Kind::Sibilant, -6.0f}};
    using OpenTune::HandleKind;
    withAnchors.contents.front().timeGrid.handles = {
        {1, static_cast<uint8_t>(HandleKind::ClipStart), 0.0, 0.0},
        {2, static_cast<uint8_t>(HandleKind::NoteBoundary), 0.04, 0.045},
        {3, static_cast<uint8_t>(HandleKind::NoteBoundary), 0.08, 0.08},
        {4, static_cast<uint8_t>(HandleKind::ClipEnd), 0.2, 0.2}
    };
    if (!persistence.writeProjectFile(withAnchors, file.getFile()))
        return 1;
    const auto reopened = persistence.readProjectFile(file.getFile());
    if (!reopened || reopened.value().contents.size() != 1)
        return 1;
    if (reopened.value().contents.front().pitchShiftSettings.formantSemitones != -3
        || oldProject.value().contents.front().pitchShiftSettings.formantSemitones != 0) {
        std::fputs("FAIL: formant shift did not round trip or changed legacy projects\n", stderr);
        return 1;
    }
    std::puts("ProjectPersistence: formant shift survives save/reopen; legacy projects default to zero.");
    if (reopened.value().contents.front().vocalCleanup != withAnchors.contents.front().vocalCleanup
        || !oldProject.value().contents.front().vocalCleanup.empty()) {
        std::fputs("FAIL: project vocal cleanup did not round trip or changed legacy projects\n", stderr);
        return 1;
    }
    std::puts("ProjectPersistence: edited breath and sibilant gains survive save/reopen.");
    const auto savedContent = persistence.toValueTree(reopened.value())
        .getChildWithName("Contents").getChild(0);
    const auto& corrections = reopened.value().contents.front().correctionSegments;
    const auto& notes = reopened.value().contents.front().notes;
    if (notes.size() != 2 || notes[0].outgoingTransitionSeconds != 0.0
        || notes[0].flexTuneCents != 75.0f || notes[0].humanize != 0.375f
        || notes[1].flexTuneCents != 0.0f || notes[1].humanize != 0.0f
        || notes[1].outgoingTransitionSeconds != -1.0
        || savedContent.getChildWithName("Notes").getChild(1).hasProperty("outgoingTransitionSeconds")) {
        std::fputs("FAIL: standalone transition override or Auto did not round trip\n", stderr);
        return 1;
    }
    std::puts("ProjectPersistence: explicit zero and implicit Auto transition round-trip.");
    if (!savedContent.hasProperty("pitchOriginSeconds")
        || reopened.value().contents.front().pitchOriginSeconds != origin
        || static_cast<double>(savedContent.getProperty("pitchOriginSeconds")) != origin
        || corrections.size() != 1 || corrections.front().startFrame != 3
        || corrections.front().endFrame != 5 || corrections.front().f0Data != correction.f0Data)
    {
        std::fputs("FAIL: project reopen lost the copied clip's F0 origin or correction frames\n", stderr);
        return 1;
    }
    const auto& anchors = reopened.value().contents.front().timeGrid.handles;
    const auto& expected = withAnchors.contents.front().timeGrid.handles;
    if (anchors.size() != expected.size()) {
        std::fputs("FAIL: project reopen lost note anchors\n", stderr);
        return 1;
    }
    std::vector<OpenTune::TimeHandle> handles;
    for (size_t i = 0; i < anchors.size(); ++i) {
        const auto& a = anchors[i];
        const auto& e = expected[i];
        if (a.id != e.id || a.kind != e.kind || a.sourceSeconds != e.sourceSeconds
            || a.outputSeconds != e.outputSeconds)
            return 1;
        handles.push_back({a.id, a.sourceSeconds, a.outputSeconds, static_cast<HandleKind>(a.kind)});
    }
    if (!OpenTune::TimeGridSnapshot::makeFromHandles(std::move(handles)))
        return 1;
    std::puts("ProjectPersistence: warped note anchors survive save/reopen.");
    std::puts("ProjectPersistence: copied F0 origin and correction frames survive reopen; legacy projects load.");
}
