#include "EditorService.h"
#include "EditTools.h"
#include "Utils/AppPreferences.h"
#include "Utils/LocalizationManager.h"

#include <atomic>
#include <exception>
#include <stdexcept>

namespace OpenTune::MCP {
namespace {

EditorService* activeEditor = nullptr;
#if JucePlugin_Build_Standalone
constexpr auto localMcpHost = AppPreferences::LocalMcpHost::standalone;
#else
constexpr auto localMcpHost = AppPreferences::LocalMcpHost::plugin;
#endif

CatalogProvider onMessageThread(const std::shared_ptr<CatalogProvider>& provider)
{
    return [weak = std::weak_ptr<CatalogProvider>(provider)]() -> std::optional<Catalog> {
        struct Request {
            juce::WaitableEvent finished;
            std::optional<Catalog> result;
            std::atomic<bool> cancelled{false};
        };
        auto request = std::make_shared<Request>();
        if (!juce::MessageManager::callAsync([weak, request] {
            if (const auto fn = weak.lock(); fn && !request->cancelled.load()) {
                try {
                    request->result = (*fn)();
                } catch (...) {
                }
            }
            request->finished.signal();
        }))
            return std::nullopt;
        for (int i = 0; i < 20 && !weak.expired(); ++i)
            if (request->finished.wait(50))
                return std::move(request->result);
        request->cancelled.store(true);
        return std::nullopt;
    };
}

enum class EditRequestState { queued, running, cancelled };

std::optional<juce::var> editOnMessageThread(const std::weak_ptr<EditorEditFunction>& weak,
    const juce::String& name, const juce::var& args)
{
    struct Request {
        juce::WaitableEvent finished;
        std::atomic<EditRequestState> state{EditRequestState::queued};
        std::optional<juce::var> result;
        std::exception_ptr failure;
    };
    auto request = std::make_shared<Request>();
    if (!juce::MessageManager::callAsync([weak, request, name, args] {
        auto expected = EditRequestState::queued;
        if (const auto edit = weak.lock(); edit && request->state.compare_exchange_strong(expected, EditRequestState::running)) {
            try {
                request->result = (*edit)(name, args);
            } catch (...) {
                request->failure = std::current_exception();
            }
        }
        request->finished.signal();
    }))
        return std::nullopt;

    bool done = false;
    for (int i = 0; i < 20 && !weak.expired(); ++i)
        if ((done = request->finished.wait(50)))
            break;
    if (!done) {
        auto expected = EditRequestState::queued;
        if (request->state.compare_exchange_strong(expected, EditRequestState::cancelled))
            return std::nullopt;
        request->finished.wait();
    }
    if (request->failure)
        std::rethrow_exception(request->failure);
    return std::move(request->result);
}

class PreferencesPage final : public juce::Component, private juce::Timer {
public:
    explicit PreferencesPage(EditorService& service) : service_(service)
    {
        enabled_.setButtonText(LOC_RAW("Enable local MCP server"));
        enabled_.onClick = [this] { service_.setEnabled(enabled_.getToggleState()); refresh(); };
        allowEdits_.setButtonText(LOC_RAW("Allow edits"));
        allowEdits_.onClick = [this] {
            const bool saved = service_.setEditsAllowed(allowEdits_.getToggleState());
            editsError_.setText(saved ? juce::String{}
                : LOC_RAW("Could not save Allow edits. Edits are blocked here, but may still be allowed in other apps."),
                juce::dontSendNotification);
            resized();
            refresh();
        };
        portLabel_.setText(LOC_RAW("Port"), juce::dontSendNotification);
        port_.setTitle(LOC_RAW("Port"));
        port_.setText(juce::String(service_.port()), false);
        port_.onReturnKey = [this] { applyPort(); };
        applyPort_.setButtonText(LOC_RAW("Apply port"));
        applyPort_.onClick = [this] { applyPort(); };
        address_.setReadOnly(true);
        address_.setTitle(LOC_RAW("MCP endpoint"));
        info_.setText(LOC_RAW("Any local client can edit when allowed. AI edits can be undone. The server stops when this editor closes."),
                      juce::dontSendNotification);
        info_.setJustificationType(juce::Justification::centredLeft);
        addAndMakeVisible(enabled_);
        addAndMakeVisible(allowEdits_);
        addAndMakeVisible(editsError_);
        addAndMakeVisible(portLabel_);
        addAndMakeVisible(port_);
        addAndMakeVisible(applyPort_);
        addAndMakeVisible(portError_);
        addAndMakeVisible(address_);
        addAndMakeVisible(info_);
        refresh();
        startTimerHz(4);
    }

    void resized() override
    {
        auto area = getLocalBounds().reduced(16);
        enabled_.setBounds(area.removeFromTop(32));
        allowEdits_.setBounds(area.removeFromTop(32));
        editsError_.setBounds(area.removeFromTop(editsError_.getText().isEmpty() ? 0 : 32));
        area.removeFromTop(6);
        auto portRow = area.removeFromTop(28);
        portLabel_.setBounds(portRow.removeFromLeft(44));
        port_.setBounds(portRow.removeFromLeft(80));
        portRow.removeFromLeft(8);
        applyPort_.setBounds(portRow.removeFromLeft(112));
        portError_.setBounds(area.removeFromTop(24));
        address_.setBounds(area.removeFromTop(28));
        info_.setBounds(area.removeFromTop(60));
    }

private:
    void applyPort()
    {
        if (service_.activeElsewhere())
            return;
        const auto port = AppPreferences::parseLocalMcpPort(port_.getText());
        if (!port || !service_.setPort(*port)) {
            portError_.setText(LOC_RAW("Enter a port from 1024 to 65535."), juce::dontSendNotification);
            return;
        }
        port_.setText(juce::String(*port), false);
        portError_.setText({}, juce::dontSendNotification);
        refresh();
    }

    void refresh()
    {
        const bool editable = !service_.activeElsewhere();
        if (editable && !port_.isEnabled())
            port_.setText(juce::String(service_.port()), false);
        enabled_.setEnabled(editable);
        allowEdits_.setEnabled(editable);
        port_.setEnabled(editable);
        applyPort_.setEnabled(editable);
        enabled_.setToggleState(service_.enabled(), juce::dontSendNotification);
        allowEdits_.setToggleState(service_.editsAllowed(), juce::dontSendNotification);
        const auto address = service_.endpoint();
        if (address_.getText() != address)
            address_.setText(address, false);
    }

    void timerCallback() override { refresh(); }

    EditorService& service_;
    juce::ToggleButton enabled_, allowEdits_;
    juce::Label portLabel_, portError_, editsError_;
    juce::TextEditor port_;
    juce::TextButton applyPort_;
    juce::TextEditor address_;
    juce::Label info_;
};

} // namespace

EditorService::EditorService(AppPreferences& preferences, CatalogProvider provider,
                             OpenTuneAudioProcessor& processor, std::function<NoteGeneratorParams()> tuningParams,
                             EditorHistoryReplay historyReplay)
    : preferences_(preferences), readCatalog_(std::move(provider)), processor_(processor),
      tuningParams_(std::move(tuningParams)), historyReplay_(std::move(historyReplay))
{
    if (!activeElsewhere() && preferences_.getLocalMcpEnabled())
        setEnabled(true);
}

EditorService::~EditorService()
{
    stopListener();
    if (enabled())
        activeEditor = nullptr;
}

void EditorService::setEnabled(bool enable)
{
    if (activeElsewhere() || enable == enabled())
        return;
    if (enable) {
        activeEditor = this;
        restartListener(port());
    } else {
        stopListener();
        activeEditor = nullptr;
    }
    preferences_.setLocalMcpEnabled(enable);
}

void EditorService::restartListener(int port)
{
    stopListener();
    const CatalogProvider catalog = [this, sessionId = juce::Uuid().toString()] {
        auto snapshot = readCatalog_();
        if (snapshot)
            snapshot->sessionId = sessionId;
        return snapshot;
    };
    requestCatalog_ = std::make_shared<CatalogProvider>(catalog);
    requestEdit_ = std::make_shared<EditorEditFunction>([this, catalog](const juce::String& name, const juce::var& args) {
        if (!editsAllowed())
            throw std::invalid_argument("MCP edits are off. Enable Allow edits in OpenTune Preferences → MCP.");
        auto snapshot = catalog();
        if (!snapshot)
            throw std::invalid_argument("The OpenTune editor snapshot is unavailable. Read get_notes before retrying.");
        if (name == historyToolName)
            return editHistory(processor_, snapshot->sessionId, args, historyReplay_);
        const auto scheme = preferences_.getAudioEditingScheme();
        const auto tuning = tuningParams_();
        if (name == editClipToolName)
            return applyEditorClipEdit(processor_, std::move(*snapshot), args, tuning, scheme);
        return applyEditorNoteEdits(processor_, std::move(*snapshot), args, tuning.retuneSpeed,
            AudioEditingScheme::followsManualSegmentsWithNotePitch(scheme));
    });
    auto server = std::make_unique<LocalServer>(onMessageThread(requestCatalog_), EditAccess{
        [this] { return editsAllowed(); },
        [weak = std::weak_ptr<EditorEditFunction>(requestEdit_)](const juce::String& name, const juce::var& args) {
            return editOnMessageThread(weak, name, args);
        }});
    if (server->start(port))
        server_ = std::move(server);
    else {
        requestCatalog_.reset();
        requestEdit_.reset();
    }
}

void EditorService::stopListener()
{
    requestCatalog_.reset();
    requestEdit_.reset();
    server_.reset();
}

bool EditorService::enabled() const { return activeEditor == this; }
bool EditorService::activeElsewhere() const { return activeEditor != nullptr && activeEditor != this; }
bool EditorService::editsAllowed() const { return preferences_.getLocalMcpEditsAllowed(); }

bool EditorService::setEditsAllowed(bool allow)
{
    return !activeElsewhere() && preferences_.setLocalMcpEditsAllowed(allow);
}

int EditorService::port() const { return preferences_.getLocalMcpPort(localMcpHost); }

bool EditorService::setPort(int port)
{
    if (activeElsewhere() || !preferences_.setLocalMcpPort(localMcpHost, port))
        return false;
    if (enabled() && (!server_ || server_->port() != port))
        restartListener(port);
    return true;
}

juce::String EditorService::endpoint() const
{
    if (server_)
        return "http://127.0.0.1:" + juce::String(server_->port()) + "/mcp";
    if (activeElsewhere())
        return LOC_RAW("Enabled in another OpenTune editor");
    return enabled() ? LOC_RAW("Could not listen on this port. Try a different port.") : LOC(kOff);
}

TabbedPreferencesDialog::PageSpec EditorService::preferencePage()
{
    return {"MCP", std::make_unique<PreferencesPage>(*this), 276};
}

} // namespace OpenTune::MCP
