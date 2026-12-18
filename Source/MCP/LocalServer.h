#pragma once

#include "Protocol.h"
#include <juce_core/juce_core.h>

namespace OpenTune::MCP {

class LocalServer final : private juce::Thread {
public:
    explicit LocalServer(CatalogProvider);
    ~LocalServer() override;

    bool start(int port);
    int port() const { return listener_.getBoundPort(); }

private:
    void run() override;
    void serve(juce::StreamingSocket&);

    juce::StreamingSocket listener_;
    CatalogProvider provider_;
};

} // namespace OpenTune::MCP
