#include "Utils/ProjectPersistence.h"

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

    auto tree = persistence.toValueTree(snapshot);
    auto content = tree.getChildWithName("Contents").getChild(0);
    content.removeProperty("f0OriginSeconds", nullptr);
    const auto oldProject = persistence.fromValueTree(tree);
    if (!oldProject || oldProject.value().contents.size() != 1
        || oldProject.value().contents.front().f0OriginSeconds != 0.0)
    {
        std::fputs("FAIL: project without an F0 origin no longer loads\n", stderr);
        return 1;
    }

    content.setProperty("f0OriginSeconds", std::numeric_limits<double>::infinity(), nullptr);
    const auto invalidOrigin = persistence.fromValueTree(tree);
    if (!invalidOrigin || invalidOrigin.value().contents.front().f0OriginSeconds != 0.0)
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
    if (!persistence.writeProjectFile(loaded.value(), file.getFile()))
        return 1;
    const auto reopened = persistence.readProjectFile(file.getFile());
    if (!reopened || reopened.value().contents.size() != 1)
        return 1;
    const auto savedContent = persistence.toValueTree(reopened.value())
        .getChildWithName("Contents").getChild(0);
    const auto& corrections = reopened.value().contents.front().correctionSegments;
    const auto& notes = reopened.value().contents.front().notes;
    if (notes.size() != 2 || notes[0].outgoingTransitionSeconds != 0.0
        || notes[1].outgoingTransitionSeconds != -1.0
        || savedContent.getChildWithName("Notes").getChild(1).hasProperty("outgoingTransitionSeconds")) {
        std::fputs("FAIL: standalone transition override or Auto did not round trip\n", stderr);
        return 1;
    }
    std::puts("ProjectPersistence: explicit zero and implicit Auto transition round-trip.");
    if (!savedContent.hasProperty("f0OriginSeconds")
        || reopened.value().contents.front().f0OriginSeconds != origin
        || static_cast<double>(savedContent.getProperty("f0OriginSeconds")) != origin
        || corrections.size() != 1 || corrections.front().startFrame != 3
        || corrections.front().endFrame != 5 || corrections.front().f0Data != correction.f0Data)
    {
        std::fputs("FAIL: project reopen lost the copied clip's F0 origin or correction frames\n", stderr);
        return 1;
    }
    std::puts("ProjectPersistence: copied F0 origin and correction frames survive reopen; legacy projects load.");
}
