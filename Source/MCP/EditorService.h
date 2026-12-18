#pragma once

#include "Editor/Preferences/TabbedPreferencesDialog.h"
#include "LocalServer.h"

namespace OpenTune {
class AppPreferences;
class OpenTuneAudioProcessor;
namespace PluginUI { class ReferenceEditor; }

namespace MCP {

class EditorService {
public:
    EditorService(AppPreferences&, CatalogProvider);
    ~EditorService();

    TabbedPreferencesDialog::PageSpec preferencePage();
    void setEnabled(bool);
    bool enabled() const;
    bool activeElsewhere() const;
    juce::String endpoint() const;

private:
    AppPreferences& preferences_;
    CatalogProvider readCatalog_;
    std::shared_ptr<CatalogProvider> requestCatalog_;
    std::unique_ptr<LocalServer> server_;
    bool startFailed_ = false;
};

Catalog standaloneCatalog(OpenTuneAudioProcessor&);
std::optional<Catalog> pluginCatalog(OpenTuneAudioProcessor&, const PluginUI::ReferenceEditor*);

} // namespace MCP
} // namespace OpenTune
