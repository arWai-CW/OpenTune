#pragma once

#include <juce_core/juce_core.h>
#include <optional>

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

juce::File directoryFor(OpenTuneDocumentController&);
juce::File openDirectoryFor(OpenTuneDocumentController&);
bool exportEdits(OpenTuneDocumentController&, const juce::File&, bool replace = true);
ImportResult importEdits(OpenTuneDocumentController&, const juce::File&);
bool writeBackup(const juce::File& directory, const juce::MemoryBlock&, juce::Time now);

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
