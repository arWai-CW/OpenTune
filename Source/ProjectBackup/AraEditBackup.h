#pragma once

#include <juce_core/juce_core.h>
#include <optional>
#include <unordered_map>

namespace ARA::PlugIn { class StoreObjectsFilter; }

namespace OpenTune {

class OpenTuneDocumentController;

namespace ProjectBackup {

struct ImportResult
{
    bool ok{false};
    int total{0};
    int restored{0};
};

// 備份分析證據：僅擷取每個 modification 的分析層標頭資訊，
// 不還原音符／校正等編輯內容，也不直接寫入文件。
// 用途是 document controller 重新綁定後判定「此 clip 曾經分析過」，
// 作為保守 recovery 的觸發證據。
struct BackupAnalysisEvidence
{
    juce::String parentSourcePersistentId;
    bool analysisEvidence{false};   // Ready F0 或 pending/Extracting continuation
    double windowStartSeconds{-1.0};
    double windowEndSeconds{-1.0};
    double sourceSampleRate{0.0};   // 0 表示該記錄沒有 F0 stamp
    juce::int64 numSamples{0};
    int numChannels{0};
};

juce::File directoryFor(OpenTuneDocumentController&);
juce::File openDirectoryFor(OpenTuneDocumentController&);
bool exportEdits(OpenTuneDocumentController&, const juce::File&, bool replace = true);
ImportResult importEdits(OpenTuneDocumentController&, const juce::File&);
bool writeBackup(const juce::File& directory, const juce::MemoryBlock&, juce::Time now);
// 讀取指定備份目錄中最新 .otedits 的分析證據表（鍵為 modification persistentID）。
// 檔案缺失或格式不符時回傳空表，不擲例外。
std::unordered_map<juce::String, BackupAnalysisEvidence> loadNewestBackupAnalysisEvidence(const juce::File& directory);

class ArchiveCapture final : public juce::OutputStream
{
public:
    explicit ArchiveCapture(juce::OutputStream& destination) : destination_(destination) {}
    static bool coversDocument(OpenTuneDocumentController&, const ARA::PlugIn::StoreObjectsFilter&) noexcept;
    bool write(const void*, size_t) override;
    void flush() override { destination_.flush(); }
    juce::int64 getPosition() override { return destination_.getPosition(); }
    bool setPosition(juce::int64) override;
    void queueBackup(OpenTuneDocumentController&) noexcept;

private:
    juce::OutputStream& destination_;
    juce::MemoryBlock bytes_;
    std::optional<juce::MemoryOutputStream> copy_{std::in_place, bytes_, false};
    bool complete_{true};
};

} // namespace ProjectBackup
} // namespace OpenTune
