#pragma once

#include "Editor/Preferences/TabbedPreferencesDialog.h"
#include "LocalServer.h"
#include "Utils/NoteGeneratorTypes.h"

namespace OpenTune {
class AppPreferences;
class OpenTuneAudioProcessor;
class UndoAction;
namespace PluginUI { class ReferenceEditor; }

namespace MCP {

using EditorHistoryReplay = std::function<bool(bool, UndoAction*)>;
using EditorEditFunction = std::function<juce::var(const juce::String&, const juce::var&)>;

class EditorService {
public:
    EditorService(AppPreferences&, CatalogProvider, OpenTuneAudioProcessor&,
                  std::function<NoteGeneratorParams()>, EditorHistoryReplay);
    ~EditorService();

    TabbedPreferencesDialog::PageSpec preferencePage();
    void setEnabled(bool);
    bool enabled() const;
    bool activeElsewhere() const;
    bool editsAllowed() const;
    bool setEditsAllowed(bool);
    int port() const;
    bool setPort(int);
    juce::String endpoint() const;

private:
    void restartListener(int port);
    void stopListener();

    AppPreferences& preferences_;
    CatalogProvider readCatalog_;
    OpenTuneAudioProcessor& processor_;
    std::function<NoteGeneratorParams()> tuningParams_;
    EditorHistoryReplay historyReplay_;
    std::shared_ptr<CatalogProvider> requestCatalog_;
    std::shared_ptr<EditorEditFunction> requestEdit_;
    std::unique_ptr<LocalServer> server_;
};

Catalog standaloneCatalog(OpenTuneAudioProcessor&);
std::optional<Catalog> pluginCatalog(OpenTuneAudioProcessor&, const PluginUI::ReferenceEditor*);
juce::var applyEditorNoteEdits(OpenTuneAudioProcessor&, Catalog, const juce::var&,
                              float defaultRetuneSpeed, bool shiftManualWithPitchMoves);
juce::var applyEditorClipEdit(OpenTuneAudioProcessor&, Catalog, const juce::var&,
                              const NoteGeneratorParams&, AudioEditingScheme::Scheme);
juce::var editHistory(OpenTuneAudioProcessor&, const juce::String& sessionId,
                      const juce::var&, const EditorHistoryReplay&);

} // namespace MCP
} // namespace OpenTune
