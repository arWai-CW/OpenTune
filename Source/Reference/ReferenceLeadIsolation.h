#pragma once

#include "Inference/F0InferenceService.h"
#include "ReferenceLeadRange.h"

#include <juce_audio_basics/juce_audio_basics.h>
#include <onnxruntime_cxx_api.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace OpenTune {

struct EditableContentSnapshot;
class PitchCurveSnapshot;

namespace ReferenceLeadIsolation {

inline constexpr auto modelDownloadUrl =
    "https://github.com/TRvlvr/model_repo/releases/download/all_public_uvr_models/UVR_MDXNET_KARA_2.onnx";

struct ModelVersion
{
    juce::File file;
    int64_t bytes{0};
    juce::Time modified;

    bool operator==(const ModelVersion& other) const noexcept
    {
        return file == other.file && bytes == other.bytes && modified == other.modified;
    }
};

ModelVersion readModelVersion(const juce::File&);

struct Input
{
    ContentKey key;
    std::shared_ptr<const juce::AudioBuffer<float>> buffer;
    UsedRange range;
    double sampleRate{0};
    uint64_t audioRevision{0};

    CacheKey cacheKey() const { return range.cacheKey(key); }
};

Input makeInput(ContentKey key, const EditableContentSnapshot& content, const ContentTimelineProjection& projection);

struct Run
{
    std::atomic<bool> cancelled{false};
    std::atomic<int> progress{0};
    std::shared_ptr<F0RunOwnerState> f0Owner{std::make_shared<F0RunOwnerState>()};
    void attachInference(const std::shared_ptr<F0InferenceService>&);
    Ort::RunOptions& beginSeparation();
    void cancel() noexcept;

private:
    std::mutex mutex_;
    Ort::RunOptions options_{nullptr};
    std::shared_ptr<F0InferenceService> inference_;
};

bool hasHarmony(const Input&, F0InferenceService&, Run&);
std::vector<float> separateLead(const Input&, Ort::Session&, Run&,
                                const std::function<void(float)>&);
std::shared_ptr<const PitchCurveSnapshot> analyzeLead(
    const Input&, Ort::Session&, F0InferenceService&, Run&, const std::function<void(float)>&);
Ort::Session openModel(const juce::File&, Ort::Env&);

} // namespace ReferenceLeadIsolation
} // namespace OpenTune
