#pragma once

#include <juce_core/juce_core.h>

#include <optional>

#include "../Content/ContentState.h"
#include "../Content/OriginalF0InputStamp.h"
#include "../Utils/SourceWindow.h"

namespace OpenTune {
namespace AraContentArchive {

constexpr int kVersion = 10;
constexpr int kVersionExplicitSourceEnd = 9;
constexpr int kVersionF0Continuation = 10;
// 容器檔頭（writeInt 三連）：magic "OTAC"、版本下限與記錄上限。
// 寫入、還原與備份證據解析共用同一組常數。
constexpr int kContainerMagic = 0x4F544143;
constexpr int kVersionMin = 3;
constexpr int kMaxRecords = 4096;

struct ArchivedSourceWindow
{
    juce::String sourcePersistentId;
    double startSeconds{0.0};
    double endSeconds{0.0};
};

struct RestoredModificationContent
{
    ContentState content;
    bool analysisContinuationPending{false};
    std::optional<OriginalF0InputStamp> originalF0InputStamp;
};

void writeSourceWindowToArchive(const SourceWindow& window, juce::XmlElement& element);

// R7 的纯解析半：只读 XML 与版本号，不访问宿主对象。
std::optional<ArchivedSourceWindow> readArchivedSourceWindow(const juce::XmlElement& element,
                                                             int archiveVersion);

void serializeAudioModificationContent(const ContentState& content,
                                       bool analysisContinuationPending,
                                       const std::optional<OriginalF0InputStamp>& originalF0InputStamp,
                                       juce::XmlElement& element);

std::optional<RestoredModificationContent> restoreAudioModificationContent(
    const juce::XmlElement& element, SourceWindow sourceWindow, int archiveVersion);

} // namespace AraContentArchive
} // namespace OpenTune
