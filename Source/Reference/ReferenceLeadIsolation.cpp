#include "ReferenceLeadIsolation.h"
#include "Content/EditableContentSnapshot.h"
#include "DSP/ResamplingManager.h"
#include "Inference/ModelFactory.h"
#include "Utils/PitchCurve.h"
#include "Utils/TimeCoordinate.h"

#include <juce_dsp/juce_dsp.h>
#include <array>
#include <cmath>
#include <complex>
#include <limits>
#include <stdexcept>

namespace OpenTune::ReferenceLeadIsolation {
namespace {

constexpr int fftSize = 5120;
constexpr int hop = 1024;
constexpr int bins = fftSize / 2 + 1;
constexpr int retainedBins = 2048;
constexpr int frames = 256;
constexpr int margin = 24;
constexpr int step = frames - 2 * margin;
constexpr int rate = 44100;
using Complex = juce::dsp::Complex<float>;

class SpectrogramFFT
{
public:
    SpectrogramFFT()
    {
        for (int r = 0; r < 5; ++r)
            for (int k = 0; k < fftSize; ++k)
                twiddle_[r][k] = std::polar(1.0f, -juce::MathConstants<float>::twoPi * r * k / fftSize);
    }

    void forward(const std::array<float, fftSize>& time, std::array<Complex, bins>& half)
    {
        for (int r = 0; r < 5; ++r)
        {
            for (int n = 0; n < 1024; ++n)
                input_[n] = time[n * 5 + r];
            fft_.perform(input_.data(), lanes_[r].data(), false);
        }
        for (int k = 0; k < bins; ++k)
        {
            Complex value{};
            for (int r = 0; r < 5; ++r)
                value += lanes_[r][k % 1024] * twiddle_[r][k];
            half[k] = value;
        }
    }

    void inverse(const std::array<Complex, bins>& half, std::array<float, fftSize>& time)
    {
        for (int r = 0; r < 5; ++r)
        {
            for (int k = 0; k < 1024; ++k)
            {
                Complex value{};
                for (int j = 0; j < 5; ++j)
                {
                    const int index = j * 1024 + k;
                    const auto x = index < bins ? half[index] : std::conj(half[fftSize - index]);
                    value += x * std::conj(twiddle_[r][index]);
                }
                input_[k] = value;
            }
            fft_.perform(input_.data(), lanes_[r].data(), true);
            for (int n = 0; n < 1024; ++n)
                time[n * 5 + r] = lanes_[r][n].real() / 5.0f;
        }
    }

private:
    juce::dsp::FFT fft_{10};
    std::array<Complex, 1024> input_;
    std::array<std::array<Complex, 1024>, 5> lanes_;
    std::array<std::array<Complex, fftSize>, 5> twiddle_;
};

int reflect(int64_t x, int n)
{
    if (x >= 0 && x < n)
        return static_cast<int>(x);
    if (n <= 1)
        return 0;
    const auto period = 2LL * (n - 1);
    x %= period;
    if (x < 0)
        x += period;
    return static_cast<int>(x < n ? x : period - x);
}

void checkCancelled(const Run& run)
{
    if (run.cancelled.load())
        throw std::runtime_error("Reference analysis cancelled");
}

std::vector<float> extract(const float* samples, int length, int sampleRate,
                           F0InferenceService& f0, Run& run, int& outHop, int& outRate,
                           const std::function<void(float)>& progress, bool* harmony)
{
    checkCancelled(run);
    const auto config = f0.snapshotExtractionConfig();
    const auto model = ModelFactory::resolveF0ModelVersion(config.modelType, config.modelDirectory);
    std::string backend;
    auto result = f0.extractF0ForAnalysis(samples, static_cast<size_t>(length), sampleRate, run.f0Owner,
                                          config, model, outHop, outRate, backend, progress, harmony);
    if (!result.ok())
        throw std::runtime_error(result.error().fullMessage());
    return std::move(result).value();
}

} // namespace

ModelVersion readModelVersion(const juce::File& file)
{
    return file.existsAsFile() ? ModelVersion{file, file.getSize(), file.getLastModificationTime()}
                               : ModelVersion{file, 0, {}};
}

Input makeInput(ContentKey key, const EditableContentSnapshot& content)
{
    const auto& native = content.nativeSource;
    if (native.buffer == nullptr || native.buffer->getNumChannels() == 0 || native.sampleRate <= 0)
        return {};
    const auto start = TimeCoordinate::secondsToSamplesNearest(
        content.sourceWindow.sourceStartSeconds, native.sampleRate) - native.firstSourceSample;
    const auto end = TimeCoordinate::secondsToSamplesNearest(
        content.sourceWindow.sourceEndSeconds, native.sampleRate) - native.firstSourceSample;
    const auto count = std::min<int64_t>(end, native.buffer->getNumSamples()) - start;
    if (start < 0 || count <= 0)
        return {};
    return {key, native.buffer, static_cast<int>(start), static_cast<int>(count),
            native.sampleRate, native.audioRevision, content.pitchCurve->getOriginSeconds()};
}

void Run::attachInference(const std::shared_ptr<F0InferenceService>& inference)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    checkCancelled(*this);
    inference_ = inference;
}

Ort::RunOptions& Run::beginSeparation()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    checkCancelled(*this);
    if (static_cast<OrtRunOptions*>(options_) == nullptr)
        options_ = Ort::RunOptions{};
    return options_;
}

void Run::cancel() noexcept
{
    cancelled.store(true);
    std::shared_ptr<F0InferenceService> inference;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (static_cast<OrtRunOptions*>(options_) != nullptr)
            try { options_.SetTerminate(); } catch (...) {}
        inference = inference_;
    }
    if (inference != nullptr)
        inference->terminateActiveRun(f0Owner);
}

bool hasHarmony(const Input& input, F0InferenceService& f0, Run& run)
{
    int f0Hop = 0, f0Rate = 0;
    bool detected = false;
    extract(input.buffer->getReadPointer(0, input.start), input.length, input.sampleRate,
            f0, run, f0Hop, f0Rate, {}, &detected);
    return detected;
}

Ort::Session openModel(const juce::File& file, Ort::Env& env)
{
    juce::MemoryBlock bytes;
    if (!file.loadFileAsData(bytes))
        throw std::runtime_error("Lead isolation model is not installed");
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(std::min(4, juce::SystemStats::getNumCpus()));
    options.SetExecutionMode(ORT_SEQUENTIAL);
    options.AddConfigEntry("session.intra_op.allow_spinning", "0");
    Ort::Session session(env, bytes.getData(), bytes.getSize(), options);
    Ort::AllocatorWithDefaultOptions allocator;
    const auto isKaraTensor = [](const Ort::TypeInfo& type) {
        if (type.GetONNXType() != ONNX_TYPE_TENSOR)
            return false;
        const auto tensor = type.GetTensorTypeAndShapeInfo();
        const auto shape = tensor.GetShape();
        return tensor.GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT && shape.size() == 4
            && (shape[0] == 1 || shape[0] == -1) && shape[1] == 4
            && shape[2] == retainedBins && shape[3] == frames;
    };
    if (session.GetInputCount() != 1 || session.GetOutputCount() != 1
        || std::string(session.GetInputNameAllocated(0, allocator).get()) != "input"
        || std::string(session.GetOutputNameAllocated(0, allocator).get()) != "output"
        || !isKaraTensor(session.GetInputTypeInfo(0)) || !isKaraTensor(session.GetOutputTypeInfo(0)))
        throw std::runtime_error("Unexpected KARA 2 model signature");
    return session;
}

std::vector<float> separateLead(const Input& input, Ort::Session& session, Run& run,
                                const std::function<void(float)>& progress)
{
    auto& runOptions = run.beginSeparation();
    const auto projected = TimeCoordinate::sampleRateProject(input.length, input.sampleRate, rate);
    if (projected <= 0 || projected > std::numeric_limits<int>::max() - frames * hop)
        throw std::runtime_error("Invalid reference audio length");
    const int length = static_cast<int>(projected);

    const auto& audio = *input.buffer;
    const float* left = audio.getReadPointer(0, input.start);
    const float* right = audio.getReadPointer(std::min(1, audio.getNumChannels() - 1), input.start);
    ResamplingManager resampler;
    std::vector<float> leftStorage, rightStorage;
    if (input.sampleRate != rate)
    {
        leftStorage = resampler.downsampleForInference(left, static_cast<size_t>(input.length), input.sampleRate, rate);
        rightStorage = resampler.downsampleForInference(right, static_cast<size_t>(input.length), input.sampleRate, rate);
        left = leftStorage.data();
        right = rightStorage.data();
    }
    float peak = 0.0f;
    for (const auto* channel : {left, right})
    {
        const auto range = juce::FloatVectorOperations::findMinAndMax(channel, length);
        peak = std::max({peak, -range.getStart(), range.getEnd()});
    }
    if (peak == 0.0f)
        return std::vector<float>(static_cast<size_t>(length), 0.0f);

    auto fft = std::make_unique<SpectrogramFFT>();
    std::array<float, fftSize> window{}, time{};
    std::array<Complex, bins> spectrum{};
    for (int i = 0; i < fftSize; ++i)
        window[i] = 0.5f - 0.5f * std::cos(juce::MathConstants<float>::twoPi * i / fftSize);
    std::vector<float> backing(length, 0.0f), normalization(length, 0.0f);
    std::vector<float> tensor(4 * retainedBins * frames);
    constexpr std::array<int64_t, 4> shape{1, 4, retainedBins, frames};
    auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto features = Ort::Value::CreateTensor<float>(memory, tensor.data(), tensor.size(), shape.data(), shape.size());
    constexpr const char* inputName = "input";
    constexpr const char* outputName = "output";
    const int frameCount = 1 + length / hop;
    for (int begin = 0; begin < frameCount; begin += step)
    {
        checkCancelled(run);
        for (int c = 0; c < 2; ++c)
        {
            const auto* channel = c == 0 ? left : right;
            for (int j = 0; j < frames; ++j)
            {
                if (j % 32 == 0)
                    checkCancelled(run);
                const int start = (begin + j - margin) * hop - fftSize / 2;
                for (int i = 0; i < fftSize; ++i)
                    time[i] = channel[reflect(start + i, length)] * window[i] / peak;
                fft->forward(time, spectrum);
                for (int k = 0; k < retainedBins; ++k)
                {
                    const auto value = k < 3 ? Complex{} : spectrum[k];
                    tensor[(2 * c * retainedBins + k) * frames + j] = value.real();
                    tensor[((2 * c + 1) * retainedBins + k) * frames + j] = value.imag();
                }
            }
        }
        const auto result = session.Run(runOptions, &inputName, &features, 1, &outputName, 1);
        const auto info = result[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementCount() != tensor.size() || info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT)
            throw std::runtime_error("Unexpected lead isolation model output");
        const auto* output = result[0].GetTensorData<float>();
        for (int j = 0; j < frames; ++j)
        {
            if (j % 32 == 0)
                checkCancelled(run);
            const int start = (begin + j - margin) * hop - fftSize / 2;
            if (start >= length || start + fftSize <= 0)
                continue;
            for (int k = 0; k < retainedBins; ++k)
                spectrum[k] = {output[k * frames + j], output[(retainedBins + k) * frames + j]};
            std::fill(spectrum.begin() + retainedBins, spectrum.end(), Complex{});
            fft->inverse(spectrum, time);
            const float weight = std::min({j, frames - 1 - j, 2 * margin - 1}) / static_cast<float>(2 * margin - 1);
            for (int i = std::max(0, -start); i < std::min(fftSize, length - start); ++i)
            {
                backing[start + i] += time[i] * window[i] * weight;
                normalization[start + i] += window[i] * window[i] * weight;
            }
        }
        if (progress)
            progress(std::min(1.0f, (begin + step) / static_cast<float>(frameCount)));
    }
    for (int i = 0; i < length; ++i)
        backing[i] = left[i] - 1.065f * peak * (backing[i] / normalization[i]);
    return backing;
}

std::shared_ptr<const PitchCurveSnapshot> analyzeLead(
    const Input& input, Ort::Session& model, F0InferenceService& f0, Run& run,
    const std::function<void(float)>& progress)
{
    auto samples = separateLead(input, model, run, [&](float p) { progress(p * 0.9f); });
    int f0Hop = 0, f0Rate = 0;
    auto pitches = extract(samples.data(), static_cast<int>(samples.size()), rate, f0, run, f0Hop, f0Rate,
                           [&](float p) { progress(0.9f + p * 0.1f); }, nullptr);
    if (!std::any_of(pitches.begin(), pitches.end(), [](float hz) { return hz > 0.0f; }))
        throw std::runtime_error("No voiced lead was found");
    return std::make_shared<const PitchCurveSnapshot>(std::move(pitches), std::vector<float>{},
            std::vector<PitchCorrectionSegment>{}, f0Hop, static_cast<double>(f0Rate), 0,
            std::vector<F0FrameRange>{}, input.pitchOriginSeconds);
}

} // namespace OpenTune::ReferenceLeadIsolation
