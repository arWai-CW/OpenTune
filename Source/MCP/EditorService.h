#pragma once

#include "Editor/Preferences/TabbedPreferencesDialog.h"
#include "LocalServer.h"
#include <atomic>

namespace OpenTune {
class AppPreferences;
class OpenTuneAudioProcessor;
namespace PluginUI { class ReferenceEditor; }

namespace MCP {

class EditorService {
public:
    EditorService(AppPreferences&, CatalogProvider, OpenTuneAudioProcessor&, std::function<float()> defaultRetuneSpeed);
    ~EditorService();

    TabbedPreferencesDialog::PageSpec preferencePage();
    void setEnabled(bool);
    bool enabled() const;
    bool activeElsewhere() const;
    bool editsAllowed() const;
    void setEditsAllowed(bool);
    int port() const;
    bool setPort(int);
    juce::String endpoint() const;

private:
    void restartListener(int port);
    void stopListener();

    AppPreferences& preferences_;
    CatalogProvider readCatalog_;
    OpenTuneAudioProcessor& processor_;
    std::function<float()> defaultRetuneSpeed_;
    std::atomic<bool> editsAllowed_{false};
    std::shared_ptr<CatalogProvider> requestCatalog_;
    std::shared_ptr<std::function<juce::var(const juce::var&)>> requestEdit_;
    std::unique_ptr<LocalServer> server_;
};

Catalog standaloneCatalog(OpenTuneAudioProcessor&);
std::optional<Catalog> pluginCatalog(OpenTuneAudioProcessor&, const PluginUI::ReferenceEditor*);
juce::var applyEditorNoteEdits(OpenTuneAudioProcessor&, Catalog, const juce::var&,
                              float defaultRetuneSpeed, bool shiftManualWithPitchMoves);

} // namespace MCP
} // namespace OpenTune
