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
