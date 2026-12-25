#include "ContentEditCommandsStub.h"
#include "../Source/PluginProcessor.h"
#include "Content/EditableContentSnapshot.h"
#include "Plugin/AraPlayheadClipFollow.h"
#include "Standalone/UI/ParameterPanel.h"
#include "Standalone/UI/PianoRollComponent.h"
#include "Standalone/UI/PianoRoll/EqPopupComponent.h"
#include "Standalone/UI/PianoRoll/PianoRollTimeMap.h"
#include "Standalone/UI/PianoRoll/PianoRollToolHandler.h"
#include "Standalone/UI/PianoRoll/PitchOverviewNotes.h"
#include "Standalone/UI/PianoRoll/WaveformPreheatPlanner.h"
#include "Utils/LocalizationManager.h"
#include "Content/ContentState.h"
#include "Content/StandaloneClipContent.h"
#include "Utils/NoteEqSettings.h"
#include "Utils/PlayHeadState.h"
#include "Utils/SelectedNoteParameterEdit.h"
#include "Utils/TimeCoordinate.h"
#include "Utils/UndoManager.h"

#include <juce_graphics/juce_graphics.h>

#include <cmath>
#include <cstdio>
#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "ImageCompare.h"

namespace OpenTune {

// JUCE 软件渲染上下文转发器：仅在 strokePath 处记录传入的中心线 Path（观测），
// 其余调用全部转发继续真实绘制。复用生产 renderer 与 PianoRollComponent::drawContent
// 的实际代码路径，不新增生产测试钩子或镜像规则。
class F0StrokeRecordingContext : public juce::LowLevelGraphicsContext
{
public:
    explicit F0StrokeRecordingContext(juce::LowLevelGraphicsContext& target) : target(target) {}

    bool isVectorDevice() const override { return target.isVectorDevice(); }
    void setOrigin(juce::Point<int> origin) override { target.setOrigin(origin); }
    void addTransform(const juce::AffineTransform& transform) override { target.addTransform(transform); }
    float getPhysicalPixelScaleFactor() const override { return target.getPhysicalPixelScaleFactor(); }
    bool clipToRectangle(const juce::Rectangle<int>& area) override { return target.clipToRectangle(area); }
    bool clipToRectangleList(const juce::RectangleList<int>& area) override { return target.clipToRectangleList(area); }
    void excludeClipRectangle(const juce::Rectangle<int>& area) override { target.excludeClipRectangle(area); }
    void clipToPath(const juce::Path& path, const juce::AffineTransform& transform) override
    {
        target.clipToPath(path, transform);
    }
    void clipToImageAlpha(const juce::Image& image, const juce::AffineTransform& transform) override
    {
        target.clipToImageAlpha(image, transform);
    }
    bool clipRegionIntersects(const juce::Rectangle<int>& area) override { return target.clipRegionIntersects(area); }
    juce::Rectangle<int> getClipBounds() const override { return target.getClipBounds(); }
    bool isClipEmpty() const override { return target.isClipEmpty(); }
    void saveState() override { target.saveState(); }
    void restoreState() override { target.restoreState(); }
    void beginTransparencyLayer(float opacity) override { target.beginTransparencyLayer(opacity); }
    void endTransparencyLayer() override { target.endTransparencyLayer(); }
    void setFill(const juce::FillType& fill) override { target.setFill(fill); }
    void setOpacity(float opacity) override { target.setOpacity(opacity); }
    void setInterpolationQuality(juce::Graphics::ResamplingQuality quality) override
    {
        target.setInterpolationQuality(quality);
    }
    void fillRect(const juce::Rectangle<int>& area, bool replaceExistingContents) override
    {
        target.fillRect(area, replaceExistingContents);
    }
    void fillRect(const juce::Rectangle<float>& area) override { target.fillRect(area); }
    void fillRectList(const juce::RectangleList<float>& rects) override { target.fillRectList(rects); }
    void fillPath(const juce::Path& path, const juce::AffineTransform& transform) override
    {
        target.fillPath(path, transform);
    }
    void drawImage(const juce::Image& image, const juce::AffineTransform& transform) override
    {
        target.drawImage(image, transform);
    }
    void drawLine(const juce::Line<float>& line) override { target.drawLine(line); }
    void setFont(const juce::Font& font) override { target.setFont(font); }
    const juce::Font& getFont() override { return target.getFont(); }
    void drawGlyphs(juce::Span<const uint16_t> glyphs, juce::Span<const juce::Point<float>> positions,
                    const juce::AffineTransform& transform) override
    {
        target.drawGlyphs(glyphs, positions, transform);
    }
    std::unique_ptr<juce::ImageType> getPreferredImageTypeForTemporaryImages() const override
    {
        return target.getPreferredImageTypeForTemporaryImages();
    }
    uint64_t getFrameId() const override { return target.getFrameId(); }

    void strokePath(const juce::Path& path, const juce::PathStrokeType& strokeType,
                    const juce::AffineTransform& transform) override
    {
        strokes.push_back(path);
        target.strokePath(path, strokeType, transform);
    }

    std::vector<juce::Path> strokes;

private:
    juce::LowLevelGraphicsContext& target;
};

struct PianoRollComponentTestProbe
{
    static void toolbarMouseDown(PianoRollComponent& roll, const juce::MouseEvent& event) { roll.mouseDown(event); }
    static void toolbarMouseDrag(PianoRollComponent& roll, const juce::MouseEvent& event) { roll.mouseDrag(event); }
    static void toolbarMouseUp(PianoRollComponent& roll, const juce::MouseEvent& event) { roll.mouseUp(event); }
    static bool toolbarEscape(PianoRollComponent& roll) { return roll.keyPressed(juce::KeyPress(juce::KeyPress::escapeKey)); }
    static bool selectAll(PianoRollComponent& roll)
    {
        return roll.keyPressed(juce::KeyPress('A', juce::ModifierKeys::commandModifier, 0));
    }
    static bool hasEqPopup(const PianoRollComponent& roll) { return roll.eqPopup_ && roll.eqPopup_->isVisible(); }
    static ToolId selectedTool(const PianoRollComponent& roll) { return roll.currentTool_; }
    static ToolId rememberedPitchTool(const PianoRollComponent& roll) { return roll.rememberedPitchGroupTool_; }
    static std::optional<ToolId> rememberedDrawTool(const PianoRollComponent& roll) { return roll.rememberedDrawGroupTool_; }
    static void setCurrentTool(PianoRollComponent& roll, ToolId tool) { roll.setCurrentTool(tool); }
    static bool hasMenuTool(const PianoRollComponent& roll, ToolId tool)
    {
        const auto entries = roll.toolMenuEntries();
        return std::any_of(entries.begin(), entries.end(), [tool](const auto& entry) { return entry.tool == tool; });
    }

    static std::vector<PianoRollComponent::ToolMenuEntry> menuEntries(const PianoRollComponent& roll)
    {
        return roll.toolMenuEntries();
    }

    static PianoRollComponent::NoteResetTarget resetTarget(
        PianoRollComponent& roll, std::optional<juce::Point<int>> position = std::nullopt)
    {
        return roll.noteResetTarget(position);
    }

    static std::vector<PianoRollComponent::NoteResetEntry> resetEntries()
    {
        return PianoRollComponent::noteResetEntries();
    }

    static void resetNotes(PianoRollComponent& roll, const PianoRollComponent::NoteResetTarget& target,
                           const PianoRollComponent::NoteResetEntry& entry)
    {
        roll.resetNotes(target, entry);
    }

    static bool isDrawnPitchEntry(const PianoRollComponent::NoteResetEntry& entry)
    {
        return entry.action == PianoRollComponent::NoteReset::DrawnPitch;
    }


    static PianoRollToolHandler::Context toolContext(PianoRollComponent& roll)
    {
        return roll.buildToolHandlerContext();
    }

    // 舊 API resolveDisplayedPlayheadSeconds 已被上游重構移除：播放頭呈現改由
    // stepPlayheadPresentation（PlayheadPresentationHold + PendingSeekState）統一提交。
    // 本探針把測試輸入組成 PresentedSnapshot，走與生產心跳完全相同的呈現提交路徑。
    static double displayPlayhead(PianoRollComponent& roll, double canonical, double positionSeconds,
                                  double blockStart, bool playing, bool playStateChanged = false)
    {
        OpenTune::PlayHeadState::PresentedSnapshot presented;
        presented.positionSeconds = positionSeconds;
        presented.blockStartSeconds = blockStart;
        presented.fromProjection = playing;
        presented.transport.canonicalSeconds = canonical;
        presented.transport.isPlaying = playing;
        return OpenTune::stepPlayheadPresentation(
            roll.playheadPresentation_, roll.pendingSeek_, presented, playStateChanged);
    }

    static void seedPausedPendingSeek(PianoRollComponent& roll, double hostTimeAtGesture, double target)
    {
        OpenTune::PlayHeadState::TransportSnapshot transport;
        transport.canonicalSeconds = hostTimeAtGesture;
        transport.isPlaying = false;
        roll.pendingSeek_.onGesture(transport, target, true, false, roll.playheadPresentation_);
    }

    static void zoom(PianoRollComponent& roll, int x, double factor)
    {
        roll.beginZoomPreviewAt(x, factor);
    }

    static void zoomPitch(PianoRollComponent& roll, float y, float factor)
    {
        roll.handleVerticalZoomAt(factor, y);
    }

    static float maxPitchScroll(const PianoRollComponent& roll)
    {
        return roll.getTotalHeight() - static_cast<float>(roll.getTimelineContentViewportHeight());
    }

    static bool partiallyVisibleBlackKeyDrawn(PianoRollComponent& roll)
    {
        juce::Image keys(juce::Image::ARGB, roll.getWidth(), roll.getHeight(), true);
        juce::Graphics g(keys);
        roll.drawPianoKeyboard(g, roll.viewportState(), keys.getBounds());
        const int y = roll.rulerHeight_ + 50;
        const auto black = keys.getPixelAt(roll.pianoKeyWidth_ / 4, y);
        const auto white = keys.getPixelAt(roll.pianoKeyWidth_ * 3 / 4, y);
        if (black == white || black.isTransparent() || white.isTransparent())
        {
            std::fprintf(stderr, "Vertical zoom: partially visible black key did not draw (%08x, %08x)\n",
                         black.getARGB(), white.getARGB());
            return false;
        }
        return true;
    }

    static void endGesture(PianoRollComponent& roll)
    {
        roll.zoomDeadlineTicks_ = 0;
        roll.probeReportWindowStart_ = OpenTune::TimeCoordinate::monotonicMilliseconds();
    }

    static juce::Image capture(PianoRollComponent& roll, float scale)
    {
        juce::Image frame(juce::Image::ARGB, static_cast<int>(roll.getWidth() * scale),
                          static_cast<int>(roll.getHeight() * scale), true);
        juce::Graphics g(frame);
        g.addTransform(juce::AffineTransform::scale(scale));
        roll.paint(g);
        return frame;
    }

    static bool visibleInk(const juce::Image& layer, juce::Rectangle<int> region, float scale)
    {
        if (!layer.isValid())
            return false;
        const auto physical = (region.toFloat() * scale).getSmallestIntegerContainer()
            .getIntersection(layer.getBounds());
        juce::Image::BitmapData pixels(layer, juce::Image::BitmapData::readOnly);
        for (int y = physical.getY(); y < physical.getBottom(); ++y)
            for (int x = physical.getX(); x < physical.getRight(); ++x)
                if (pixels.getPixelColour(x, y).getAlpha() != 0)
                    return true;
        return false;
    }

    static bool markersVisible(const PianoRollComponent& roll, const EditableContentSnapshot& snapshot,
                               float scale, bool notesPrimary)
    {
        const auto view = roll.makeViewMapper();
        const auto projection = roll.activeContentProjection();
        const PianoRollTimeMap map(projection, *snapshot.timeGrid, view);
        const auto at = [&](double source, float frequency) {
            return juce::Rectangle<int>(map.sourceToX(source) - 3,
                roll.rulerHeight_ + juce::roundToInt(view.freqToY(frequency)) - 3, 7, 7);
        };
        return visibleInk(roll.contentSurface_, at(32.0, 220.0f), scale)
            && visibleInk(roll.contentSurface_, at(32.0, 440.0f), scale)
            && (notesPrimary || visibleInk(roll.waveformSurface_,
                    {map.sourceToX(32.0) - 3, roll.rulerHeight_ + 8, 7, 90}, scale));
    }

    static int staticRasters(const PianoRollComponent& roll) { return roll.staticRasterProbe_.count; }
    static int contentRasters(const PianoRollComponent& roll) { return roll.contentRasterProbe_.count; }

    // ── WaveformQuery 探针按 pass 结算验收 ──
    static int waveformQueryCount(const PianoRollComponent& roll) { return roll.waveformQueryProbe_.count; }
    static double waveformQueryTotalMs(const PianoRollComponent& roll) { return roll.waveformQueryProbe_.totalMs; }
    static void resetWaveformQueryProbe(PianoRollComponent& roll) { roll.waveformQueryProbe_ = {}; }
    static void ensureSurfaces(PianoRollComponent& roll) { roll.ensureSurfaceSizes(); }
    static void rasterWaveformFull(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items)
    {
        roll.rasterizeWaveform(items);
    }
    static void rasterWaveformStrip(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items,
                                    juce::Rectangle<int> logical, juce::Rectangle<int> physical)
    {
        roll.rasterizeWaveform(items, logical, physical);
    }

    // ── F0 缩放回归验收 ──
    static int contentStartX(const PianoRollComponent& roll) { return roll.getTimelineContentStartX(); }
    static int contentHeight(const PianoRollComponent& roll) { return roll.getTimelineContentViewportHeight(); }
    static int rulerTop(const PianoRollComponent& roll) { return roll.rulerHeight_; }
    static float renderScale(const PianoRollComponent& roll) { return roll.renderScale_; }
    static juce::Image contentSurfaceCopy(const PianoRollComponent& roll) { return roll.contentSurface_.createCopy(); }
    static PianoRollRenderer::ContentRenderItems buildItems(PianoRollComponent& roll)
    {
        return roll.buildContentRenderItems();
    }
    static ViewMapper viewMapper(PianoRollComponent& roll) { return roll.makeViewMapper(); }
    static void rasterContentStrip(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items,
                                   juce::Rectangle<int> logical, juce::Rectangle<int> physical)
    {
        roll.rasterizeContent(items, logical, physical);
    }
    static void rasterContentFull(PianoRollComponent& roll, const PianoRollRenderer::ContentRenderItems& items)
    {
        roll.rasterizeContent(items);
        roll.rasterizeWaveform(items);
    }
    // 经生产 drawContent 真实绘制一遍内容层，只取 strokePath 传入的 F0 中心线路径。
    static std::vector<juce::Path> captureF0Strokes(PianoRollComponent& roll,
                                                    const PianoRollRenderer::ContentRenderItems& items)
    {
        juce::Image canvas(juce::Image::ARGB, roll.getWidth(), roll.getHeight(), true);
        juce::LowLevelGraphicsSoftwareRenderer software(canvas);
        F0StrokeRecordingContext recorder(software);
        {
            juce::Graphics g(recorder);
            roll.drawContent(g, roll.viewportState(), roll.getTimelineViewportBounds(),
                             PianoRollComponent::ContentLayer::Notes, items);
        }
        return std::move(recorder.strokes);
    }

    // ── UI-03：命中索引查询（唯一实现）──
    static std::optional<PianoRollRenderer::ContentRenderItem> buildItem(PianoRollComponent& roll, ContentKey key)
    {
        return roll.buildContentRenderItem(key);
    }
    static std::vector<int> hitStorageIndices(PianoRollComponent& roll,
                                              const PianoRollRenderer::ContentRenderItem& item,
                                              double timelineSeconds, bool playing)
    {
        std::vector<int> out;
        for (const auto& hit : roll.queryPlayheadHitNotes(item, timelineSeconds, playing))
            out.push_back(hit.noteIndex);
        std::sort(out.begin(), out.end());
        return out;
    }
    static std::shared_ptr<const NoteIndex> itemIndex(PianoRollComponent& roll,
                                                      const PianoRollRenderer::ContentRenderItem& item)
    { return roll.noteIndexForItem(item); }

    // ── UI-03：命中集缓存（VBlank 唯一写的等价观测入口）──
    static void refreshHitCache(PianoRollComponent& roll, double timelineSeconds, bool playing)
    {
        const auto item = roll.buildContentRenderItem(roll.editedContentKey_);
        if (!item)
            return;
        roll.updatePlayheadHitCache(*item, roll.queryPlayheadHitNotes(*item, timelineSeconds, playing),
                                    timelineSeconds, playing);
    }
    static std::vector<int> cachedHitIndices(PianoRollComponent& roll,
                                             const PianoRollRenderer::ContentRenderItem& item,
                                             double timelineSeconds, bool playing)
    {
        std::vector<int> out;
        for (const auto& hit : roll.cachedPlayheadHitNotes(item, timelineSeconds, playing))
            out.push_back(hit.noteIndex);
        std::sort(out.begin(), out.end());
        return out;
    }
    static std::vector<int> cachedHitStorageIndices(PianoRollComponent& roll,
                                                    double timelineSeconds, bool playing)
    {
        const auto item = roll.buildContentRenderItem(roll.editedContentKey_);
        if (!item)
            return {};
        return cachedHitIndices(roll, *item, timelineSeconds, playing);
    }
    static uint64_t hitQueryCount(const PianoRollComponent& roll) { return roll.playheadHitQueryCount_; }
    static void resetHitQueryCount(PianoRollComponent& roll) { roll.playheadHitQueryCount_ = 0; }
    static bool hitCacheEmpty(const PianoRollComponent& roll)
    {
        const auto& cache = roll.playheadHitCache_;
        return cache.key.committed == nullptr && cache.key.noteIndex == nullptr
            && cache.key.displayNotes == nullptr && cache.hits.empty() && cache.hitBounds.empty();
    }
    static std::vector<juce::Rectangle<int>> cachedHitBounds(const PianoRollComponent& roll)
    {
        return roll.playheadHitCache_.hitBounds;
    }
    static std::vector<PianoRollComponent::PlayheadHitNote> cachedHits(const PianoRollComponent& roll)
    {
        return roll.playheadHitCache_.hits;
    }
    static const std::vector<Note>& draftWorkingNotes(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.workingNotes;
    }
    static juce::Rectangle<int> highlightBounds(PianoRollComponent& roll, const std::vector<Note>& notes,
                                                const PianoRollComponent::PlayheadHitNote& hit,
                                                const TimelineViewportCamera& camera)
    {
        return roll.playheadHighlightBounds(notes, hit, camera);
    }
    static void setPlayheadForPaint(PianoRollComponent& roll, double seconds, bool playing)
    {
        roll.playheadPresentation_.reset(seconds);
        roll.playheadIsPlayingForPaint_ = playing;
    }
    static void beginNoteDraft(PianoRollComponent& roll) { roll.beginNoteDraft(); }
    static void clearNoteDraft(PianoRollComponent& roll) { roll.clearNoteDraft(); }
    static void replaceDraftIndex(PianoRollComponent& roll)
    {
        auto& draft = roll.interactionState_.noteDraft;
        draft.noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(draft.workingNotes));
        ++draft.notesRevision;
    }
    static std::weak_ptr<const NoteIndex> draftIndex(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.noteIndex;
    }
    static bool draftActive(const PianoRollComponent& roll)
    {
        return roll.interactionState_.noteDraft.active;
    }
    static void applyEqSettings(PianoRollComponent& roll, const EqSettings& settings)
    {
        roll.applyEqSettingsToSelection(settings);
    }
    static void restoreDraftSnapshotIndex(PianoRollComponent& roll)
    {
        auto& draft = roll.interactionState_.noteDraft;
        draft.noteIndex = draft.baselineSnapshot ? draft.baselineSnapshot->noteIndex : nullptr;
    }
    static bool mutateDraftHitNoteInPlaceAndBumpRevision(PianoRollComponent& roll, double timelineSeconds)
    {
        auto& draft = roll.interactionState_.noteDraft;
        for (auto& note : draft.workingNotes) {
            if (timelineSeconds >= note.startTime && timelineSeconds < note.endTime) {
                // 原地改写出一个旧命中音符的几何，并推进草稿内容版本（等价 resize 编辑入口效果）。
                note.startTime = 20.0;
                note.endTime = 20.5;
                ++draft.notesRevision;
                return true;
            }
        }
        return false;
    }
    static void primeEqTargets(PianoRollComponent& roll, std::vector<int> indices, uint64_t revision)
    {
        roll.eqEditTargetIndices_ = std::move(indices);
        roll.eqEditRevision_ = revision;
    }
    static PianoRollComponent::ViewportState surfaceView(const PianoRollComponent& roll)
    {
        return roll.surfaceView_;
    }
    static void scrollHorizontally(PianoRollComponent& roll, double pixels)
    {
        roll.handleHorizontalScrollPixels(pixels);
    }

    // ── UI-06：按层脏位（唯一入口）──
    static bool notesDirty(const PianoRollComponent& roll) { return roll.contentDirty_; }
    static bool waveformDirty(const PianoRollComponent& roll) { return roll.waveformDirty_; }
    static void invalidateNotes(PianoRollComponent& roll) { roll.requestNotesRedraw(); }
    static void invalidateWaveform(PianoRollComponent& roll) { roll.requestWaveformRedraw(); }
};

} // namespace OpenTune

namespace {

using namespace OpenTune;
using Probe = PianoRollComponentTestProbe;

using OpenTune::TestSupport::samePixels;

std::shared_ptr<const EditableContentSnapshot> makeSnapshot()
{
    constexpr int seconds = 48;
    constexpr int rate = 16000;
    constexpr int hop = 160;
    constexpr int framesPerSecond = rate / hop;
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, seconds * rate);
    audio->clear();
    std::vector<float> f0(seconds * framesPerSecond, 0.0f);
    std::vector<float> energy(f0.size(), 0.0f);
    for (int start : {14, 30}) {
        Note note;
        note.startTime = start;
        note.endTime = start + 4;
        note.pitch = note.originalPitch = 220.0f;
        snapshot->notes.push_back(note);
        for (int i = start * framesPerSecond; i < (start + 4) * framesPerSecond; ++i) {
            f0[static_cast<std::size_t>(i)] = 440.0f;
            energy[static_cast<std::size_t>(i)] = 0.75f;
        }
        for (int i = start * rate; i < (start + 4) * rate; ++i)
            audio->setSample(0, i, i % 16 < 8 ? 0.85f : -0.85f);
    }
    // F0 缩放回归素材：TimeGrid 在 [20,20.5)s 压缩 0.3×、[20.5,21.5)s 展宽 1.5×。
    // 压缩段帧距 < 1px（同列相邻帧），内含一帧陡升 300→900、同列折返峰 1200、
    // 一帧陡降 →300；展宽段帧距约 3.3px，含宽列陡升/陡降与单帧有声断点；
    // 两个修正段之间留间隙，其一覆盖无声区。其余帧无声，段远离生产窗口边界。
    for (int i = 2000; i < 2020; ++i) f0[static_cast<std::size_t>(i)] = 300.0f;
    for (int i = 2020; i < 2025; ++i) f0[static_cast<std::size_t>(i)] = 900.0f;
    f0[static_cast<std::size_t>(2025)] = 1200.0f;
    for (int i = 2026; i < 2050; ++i) f0[static_cast<std::size_t>(i)] = 300.0f;
    for (int i = 2100; i < 2120; ++i) f0[static_cast<std::size_t>(i)] = 400.0f;
    for (int i = 2120; i < 2125; ++i) f0[static_cast<std::size_t>(i)] = 1000.0f;
    for (int i = 2125; i < 2130; ++i) f0[static_cast<std::size_t>(i)] = 400.0f;
    f0[static_cast<std::size_t>(2131)] = 1400.0f;
    // 压力段能量斜坡：全视口能量 min（帧 2000，压力段 A 起点）与 max（帧 2100，
    // 压力段 B 起点）都落在两条带列之外，条带局部化着色参考可被全绘 vs 条带
    // 逐像素比较检出。两压力段内部线性渐变，单帧断点取中值。
    for (int i = 2000; i <= 2049; ++i)
        energy[static_cast<std::size_t>(i)] = 0.05f + 0.40f * static_cast<float>(i - 2000) / 49.0f;
    for (int i = 2100; i <= 2131; ++i)
        energy[static_cast<std::size_t>(i)] = 0.95f - 0.45f * static_cast<float>(i - 2100) / 31.0f;
    std::vector<PitchCorrectionSegment> corrections;
    corrections.emplace_back(2005, 2030, std::vector<float>(25, 500.0f));
    corrections.emplace_back(2075, 2090, std::vector<float>(15, 700.0f));
    snapshot->audioBuffer = std::move(audio);
    snapshot->audioSampleRate = rate;
    snapshot->pitchCurve = std::make_shared<const PitchCurveSnapshot>(
        std::move(f0), std::move(energy), std::move(corrections), hop, static_cast<double>(rate));
    snapshot->timeGrid = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 20.0, 20.0, HandleKind::UserAdded},
        {3, 20.5, 20.15, HandleKind::UserAdded},
        {4, 21.5, 21.65, HandleKind::UserAdded},
        {5, 48.0, 48.0, HandleKind::ClipEnd},
    });
    snapshot->originalF0State = OriginalF0State::Ready;
    snapshot->noteTopologyInitialized = true;
    return snapshot;
}

bool verifyMovedPooledRegions(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    const ContentKey key{DomainKind::ARAAudioModification, 1};
    const TimelineContentPlacement first{key, {3.0, 2.0, 15.0, 2.0}, juce::Colours::cyan};
    TimelineContentPlacement second{key, {19.0, 2.0, 31.0, 2.0}, juce::Colours::cyan};
    PianoRollRenderer renderer;
    PianoRollRenderer::RenderContext ctx;
    ctx.width = 800;
    ctx.height = 700;
    ctx.contentStartX = 0;
    ctx.rulerHeight = 0;
    ctx.pixelsPerSecond = 25.0;
    ctx.pixelsPerSemitone = 12.0f;
    ctx.coords.pixelsPerSecond = ctx.pixelsPerSecond;
    ctx.coords.pixelsPerSemitone = ctx.pixelsPerSemitone;
    ctx.coords.maxMidi = 108.0f;
    ctx.hasF0Selection = true;

    PianoRollRenderer::ContentRenderItem item;
    item.committedSnapshot = item.ownerSnapshot = snapshot;
    item.displayNotes = &snapshot->notes;
    item.volumeEnvelope = &snapshot->volumeEnvelope;
    item.f0Timeline = F0Timeline::forCurve(*snapshot->pitchCurve);
    ctx.f0SelectionRanges = {{0, static_cast<int>(snapshot->pitchCurve->size())}};
    F0VisualCacheStore cache;

    enum class Layer { Notes, Pitch, SelectedNotes, SelectedPitch };
    for (const auto layer : {Layer::Notes, Layer::Pitch, Layer::SelectedNotes, Layer::SelectedPitch}) {
        item.notesPrimaryScheme = layer != Layer::SelectedPitch;
        second.projection.timelineStartSeconds = 19.0;
        const auto render = [&](float inactiveOpacity = 1.0f) {
            juce::Image canvas(juce::Image::ARGB, ctx.width, ctx.height, true);
            juce::Graphics g(canvas);
            const auto draw = [&](const TimelineContentPlacement& placement, float opacity) {
                switch (layer) {
                    case Layer::Notes: renderer.drawNotes(g, ctx, {placement, item, opacity}); break;
                    case Layer::Pitch: renderer.drawF0Curve(g, ctx, {placement, item, opacity}, cache); break;
                    case Layer::SelectedNotes: renderer.drawSelectedNoteHighlights(g, ctx, {placement, item}, {0, 1}); break;
                    case Layer::SelectedPitch: renderer.drawF0SelectionHighlight(g, ctx, {placement, item}); break;
                }
            };
            draw(first, 1.0f);
            draw(second, inactiveOpacity);
            cache.prune();
            return canvas;
        };
        const auto hasInkAt = [&](const juce::Image& image, double time) {
            const int x = ctx.coords.timeToX(time);
            for (int y = 0; y < image.getHeight(); ++y)
                if (image.getPixelAt(x, y).getAlpha() != 0)
                    return true;
            return false;
        };

        const auto original = render();
        if (!hasInkAt(original, 4.0) || !hasInkAt(original, 20.0)) {
            std::fprintf(stderr, "pooled region fixture did not render layer %d in both regions\n",
                         static_cast<int>(layer));
            return false;
        }

        if (layer == Layer::Notes || layer == Layer::Pitch) {
            const auto dimmed = render(0.35f);
            const auto peakAlphaAt = [&](const juce::Image& image, double time) {
                int peak = 0;
                for (int y = 0; y < image.getHeight(); ++y)
                    peak = std::max(peak, static_cast<int>(image.getPixelAt(ctx.coords.timeToX(time), y).getAlpha()));
                return peak;
            };
            if (peakAlphaAt(original, 4.0) != peakAlphaAt(dimmed, 4.0)
                || peakAlphaAt(dimmed, 20.0) == 0
                || peakAlphaAt(dimmed, 20.0) >= peakAlphaAt(original, 20.0)) {
                std::fputs("Inactive ARA placement did not dim independently\n", stderr);
                return false;
            }
        }

        for (double movedStart : {23.0, 11.0}) {
            second.projection.timelineStartSeconds = movedStart;
            const auto moved = render();
            if (!hasInkAt(moved, 4.0) || !hasInkAt(moved, movedStart + 1.0)
                || hasInkAt(moved, 20.0) || hasInkAt(moved, movedStart - 0.5)
                || hasInkAt(moved, movedStart + 2.5)) {
                std::fprintf(stderr, "moving a pooled region left pixels outside its region or hid valid content (layer %d)\n",
                             static_cast<int>(layer));
                return false;
            }
        }
    }
    return true;
}

bool verifyAraWideNoteHit(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    const ContentKey key{DomainKind::ARAAudioModification, 1};
    const TimelineContentPlacement active{key, {3.0, 2.0, 24.0, 2.0}, juce::Colours::cyan, 1};
    const TimelineContentPlacement inactive{key, {3.0, 2.0, 15.0, 2.0}, juce::Colours::cyan, 2};
    PianoRollRenderer renderer;
    PianoRollRenderer::RenderContext ctx;
    ctx.width = 250;
    ctx.height = 700;
    ctx.coords.pixelsPerSecond = 25.0;
    ctx.pixelsPerSemitone = ctx.coords.pixelsPerSemitone = 12.0f;
    ctx.coords.maxMidi = 108.0f;

    PianoRollRenderer::ContentRenderItem item;
    item.committedSnapshot = item.ownerSnapshot = snapshot;
    item.displayNotes = &snapshot->notes;
    item.volumeEnvelope = &snapshot->volumeEnvelope;
    item.f0Timeline = F0Timeline::forCurve(*snapshot->pitchCurve);
    item.notesPrimaryScheme = true;

    const auto noteY = ctx.coords.freqToY(220.0f);
    const juce::Point<int> edge{ctx.coords.timeToX(4.0), juce::roundToInt(noteY + 12.0f)};
    const juce::Point<int> outside{edge.x, juce::roundToInt(noteY + 24.0f)};
    juce::Image canvas(juce::Image::ARGB, ctx.width, ctx.height, true);
    juce::Graphics g(canvas);
    renderer.drawNotes(g, ctx, {inactive, item});
    const bool ok = canvas.getPixelAt(edge.x, edge.y).getAlpha() > 0
        && !renderer.hitTestNoteBody(ctx, {active, item}, edge)
        && renderer.hitTestNoteBody(ctx, {inactive, item}, edge)
        && !renderer.hitTestNoteBody(ctx, {inactive, item}, outside);
    if (!ok)
        std::fputs("Overlapping ARA clip note hit did not match the visible OpenDyne body\n", stderr);
    return ok;
}

bool verifyAraPlayheadClipFollow()
{
    const ContentKey key{DomainKind::ARAAudioModification, 1};
    const TimelineContentPlacement first{key, {0.0, 2.0, 0.0, 2.0}, juce::Colours::cyan, 1};
    const TimelineContentPlacement second{key, {2.0, 2.0, 0.0, 2.0}, juce::Colours::cyan, 2};
    const TimelineContentPlacement third{key, {5.0, 2.0, 0.0, 2.0}, juce::Colours::cyan, 3};
    const std::vector<TimelineContentPlacement> firstActive{first, second, third};
    const std::vector<TimelineContentPlacement> secondActive{second, first, third};
    PluginUI::AraPlayheadClipFollow follow;
    a11y::AccessibleKnob knob;
    knob.setRange(0.0, 100.0, 1.0);
    int commits = 0;
    knob.onCommit = [&] { ++commits; };

    if (follow.update(firstActive, 1.0, true, false) != 0
        || !knob.keyPressed(juce::KeyPress(juce::KeyPress::upKey))
        || !knob.hasPendingKeyboardEdit()
        || follow.update(firstActive, 2.25, true, knob.hasPendingKeyboardEdit()) != 0
        || commits != 0) {
        std::fputs("ARA clip follow did not defer a switch during a pending keyboard parameter edit\n", stderr);
        return false;
    }
    knob.commitPending();
    if (commits != 1 || knob.hasPendingKeyboardEdit()
        || follow.update(firstActive, 2.25, true, knob.hasPendingKeyboardEdit()) != second.araRegionId) {
        std::fputs("ARA clip follow did not resume after the keyboard parameter edit committed\n", stderr);
        return false;
    }

    follow = {};
    if (follow.update(firstActive, 1.0, true, false) != 0
        || follow.update(firstActive, 2.0, true, true) != 0
        || follow.update(firstActive, 2.5, true, false) != second.araRegionId
        || follow.update(secondActive, 4.0, true, false) != 0
        || follow.update(secondActive, 4.5, false, false) != 0
        || follow.update(secondActive, 5.5, false, false) != third.araRegionId
        || follow.update(firstActive, 5.5, false, false) != 0
        || follow.update(firstActive, 6.0, true, false) != 0
        || follow.update(firstActive, 5.75, false, false) != 0
        || follow.update(firstActive, 6.5, false, false) != third.araRegionId) {
        std::fputs("ARA clip follow switched in a gap or gesture, missed playback or seek, or overrode a manual activation\n",
                   stderr);
        return false;
    }
    return true;
}

bool verifyNotesWithoutAnalysis(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    auto view = roll.viewportState();
    view.camera.visibleStartSeconds = 14.0;
    view.camera.pixelsPerSecond = 100.0;
    view.pixelsPerSemitone = 12.0f;
    view.verticalScrollOffset = 300.0f;
    roll.restoreViewportState(view);

    const TimelineContentPlacement placement{{DomainKind::ARAAudioModification, 1},
                                              {2.0, 48.0, 0.0, 48.0}, juce::Colours::cyan};
    PianoRollRenderer renderer;
    PianoRollRenderer::RenderContext ctx;
    ctx.width = roll.getWidth();
    ctx.height = roll.getHeight();
    ctx.contentStartX = Probe::contentStartX(roll);
    ctx.pixelsPerSemitone = view.pixelsPerSemitone;
    ctx.coords = Probe::viewMapper(roll);

    const auto clearedCurve = PitchCurve::fromSnapshot(snapshot->pitchCurve);
    clearedCurve->replaceOriginalAnalysis({}, {}, 160, 16000.0);
    auto pending = std::make_shared<EditableContentSnapshot>(*snapshot);
    pending->pitchCurve = clearedCurve->getSnapshot();
    pending->originalF0State = OriginalF0State::NotRequested;
    const auto hasInk = [&](const std::shared_ptr<const EditableContentSnapshot>& content,
                            const std::vector<Note>& notes, bool highlight) {
        PianoRollRenderer::ContentRenderItem item;
        item.committedSnapshot = item.ownerSnapshot = content;
        item.displayNotes = &notes;
        item.volumeEnvelope = &content->volumeEnvelope;
        item.notesPrimaryScheme = true;
        const auto& curve = *content->pitchCurve;
        if (curve.size() > 0)
            item.f0Timeline = {curve.getHopSize(), curve.getSampleRate(), static_cast<int>(curve.size())};
        juce::Image canvas(juce::Image::ARGB, ctx.width, ctx.height, true);
        juce::Graphics g(canvas);
        if (highlight)
            renderer.drawSelectedNoteHighlights(g, ctx, {placement, item}, {0});
        else
            renderer.drawNotes(g, ctx, {placement, item});
        return Probe::visibleInk(canvas, canvas.getBounds(), 1.0f);
    };
    for (bool highlight : {false, true}) {
        if (hasInk(pending, {}, highlight)
            || !hasInk(pending, pending->notes, highlight)
            || !hasInk(snapshot, snapshot->notes, highlight)) {
            std::fprintf(stderr, "OpenDyne note visibility: empty, missing F0, or ready F0 case failed\n");
            return false;
        }
    }
    return true;
}

bool verifyAraClipActivation(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    const ContentKey key{DomainKind::ARAAudioModification, 1};
    const TimelineContentPlacement active{key, {3.0, 2.0, 15.0, 2.0}, juce::Colours::cyan, 1};
    const TimelineContentPlacement other{key, {19.0, 2.0, 31.0, 2.0}, juce::Colours::cyan, 2};
    roll.setReadContentSnapshot([&](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setTimelineContentPlacements({active, other});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    auto view = roll.viewportState();
    view.camera.visibleStartSeconds = 0.0;
    view.camera.pixelsPerSecond = 25.0;
    view.pixelsPerSemitone = 12.0f;
    view.verticalScrollOffset = 300.0f;
    roll.restoreViewportState(view);

    struct Listener : PianoRollComponent::Listener {
        void playheadPositionChangeRequested(double) override {}
        void araRegionActivationRequested(uint64_t id) override { requested = id; }
        uint64_t requested = 0;
    } listener;
    roll.addListener(&listener);
    const auto ctx = Probe::toolContext(roll);
    const auto mapper = ctx.getViewMapper();
    const auto posAt = [&](double seconds, float y) {
        return juce::Point<float>{static_cast<float>(mapper.timeToX(seconds)), y};
    };
    const auto pos = posAt(20.0, 400.0f);
    const auto now = juce::Time::getCurrentTime();
    const auto event = [&](juce::Point<float> point, juce::Point<float> down) {
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), point,
            juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0, &roll, &roll, now, down, now, 1, point != down);
    };
    const auto noteY = ctx.contentOriginY + mapper.freqToY(220.0f);
    const auto boxStart = posAt(3.1, noteY - 35.0f);
    const auto boxEnd = posAt(20.0, noteY + 35.0f);
    Probe::toolbarMouseDown(roll, event(pos, pos));
    Probe::toolbarMouseUp(roll, event(pos, pos));
    bool ok = listener.requested == other.araRegionId;
    ok &= Probe::selectAll(roll) && ctx.getState().noteSelection.selectedIndices == std::vector<int>{0};
    Probe::toolbarMouseDown(roll, event(boxStart, boxStart));
    Probe::toolbarMouseDrag(roll, event(boxEnd, boxStart));
    Probe::toolbarMouseUp(roll, event(boxEnd, boxStart));
    ok &= ctx.getState().noteSelection.selectedIndices == std::vector<int>{0};
    ctx.getState().noteSelection.clear();
    listener.requested = 0;
    Probe::toolbarMouseDown(roll, event(boxEnd, boxEnd));
    Probe::toolbarMouseDrag(roll, event(boxStart, boxEnd));
    Probe::toolbarMouseUp(roll, event(boxStart, boxEnd));
    ok &= listener.requested == 0 && ctx.getState().noteSelection.selectedIndices == std::vector<int>{0};
    ctx.openEqPreview(0);
    auto moved = active;
    moved.projection.timelineStartSeconds += 0.25;
    roll.setTimelineContentPlacements({moved, other});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    ok &= Probe::hasEqPopup(roll) && ctx.getState().noteSelection.selectedIndices == std::vector<int>{0};
    auto expanded = moved;
    expanded.projection = {moved.projection.timelineStartSeconds, 20.0, 14.0, 20.0};
    roll.setTimelineContentPlacements({expanded, other});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    ok &= Probe::selectAll(roll) && ctx.getState().noteSelection.selectedIndices == std::vector<int>{0, 1};
    ctx.openEqPreview(0);
    // 前面的框选拖拽在 frameSelection 里留下超出 clip 窗口的残留范围（[1397,3390]），
    // 而 addRange 会归并重叠区间，污染本步骤要验证的显式选区。这里只关心显式选区
    // 随 trim 的裁剪行为，先清掉拖拽残留。
    ctx.getState().frameSelection.clear();
    ctx.getState().frameSelection.addRange(1600, 3300);
    auto trimmed = expanded;
    const auto trimStart = snapshot->timeGrid->tauForward(30.0);
    trimmed.projection = {expanded.projection.timelineStartSeconds, 4.0, trimStart, 4.0};
    roll.setTimelineContentPlacements({trimmed, other});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    ok &= !Probe::hasEqPopup(roll) && ctx.getState().noteSelection.selectedIndices == std::vector<int>{1};
    ok &= ctx.getState().frameSelection.ranges == std::vector<std::pair<int, int>>{{3000, 3300}};
    roll.setTimelineContentPlacements({moved, other});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    ok &= Probe::selectAll(roll);
    ctx.openEqPreview(0);
    roll.setTimelineContentPlacements({other, moved});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    ok &= !Probe::hasEqPopup(roll) && ctx.getState().noteSelection.empty();

    const TimelineContentPlacement overlapping{key, {3.0, 2.0, 24.0, 2.0}, juce::Colours::cyan, 3};
    roll.setTimelineContentPlacements({overlapping, active});
    roll.setEditedContent(key, snapshot->pitchCurve, nullptr, 48000.0, true);
    Probe::setCurrentTool(roll, ToolId::Eraser);
    const auto onInactiveNote = posAt(4.0, noteY);
    const auto eraserEnd = posAt(4.5, noteY);
    listener.requested = 0;
    Probe::toolbarMouseDown(roll, event(onInactiveNote, onInactiveNote));
    Probe::toolbarMouseDrag(roll, event(eraserEnd, onInactiveNote));
    ok &= !ctx.getState().eraser.isErasing && ctx.getState().eraser.startFrame < 0;
    Probe::toolbarMouseUp(roll, event(eraserEnd, onInactiveNote));
    ok &= listener.requested == 0;
    Probe::toolbarMouseDown(roll, event(onInactiveNote, onInactiveNote));
    Probe::toolbarMouseUp(roll, event(onInactiveNote, onInactiveNote));
    ok &= listener.requested == active.araRegionId;
    roll.removeListener(&listener);
    if (!ok)
        std::fputs("ARA clip activation or active-only selection failed\n", stderr);
    return ok;
}

bool verifyZoom(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                AudioEditingScheme::Scheme scheme, float scale)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s scale %.2f: %s\n", name, scale, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent live(playhead, undo, {}, false);
    PianoRollComponent reference(playhead, undo, {}, false);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    for (auto* roll : {&live, &reference}) {
        roll->setSize(1000, 600);
        roll->setAudioEditingScheme(scheme);
        roll->setShowWaveform(true);
        roll->setShowPianoKeyboard(!notesPrimary);
        roll->setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
        roll->setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                            snapshot->audioSampleRate, placement);
        auto& cache = roll->getWaveformMipmapCache();
        while (!cache.isComplete())
            cache.buildIncremental(100.0);
    }

    auto initial = live.viewportState();
    initial.camera.visibleStartSeconds = 15.0;
    initial.camera.pixelsPerSecond = 300.0;
    initial.pixelsPerSemitone = 18.0f;
    initial.verticalScrollOffset = 520.0f;
    live.restoreViewportState(initial);
    Probe::capture(live, scale);
    if (!check(!Probe::markersVisible(live, *snapshot, scale, notesPrimary), "far markers should start offscreen"))
        return false;

    const int x = live.timelinePolicyViewportWidth() / 2;
    constexpr double factors[]{0.8, 0.8, 0.8, 0.8, 0.8, 0.8, 0.8, 1.25, 0.65, 0.65, 0.65, 0.65,
                               1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35, 1.35};
    bool sawGlobal = false;
    juce::Image last;
    for (double factor : factors) {
        const auto before = live.timelineCamera();
        Probe::zoom(live, x, factor);
        const auto after = live.timelineCamera();
        if (after.visibleStartSeconds > 0.0) {
            const double startAnchor = before.visibleStartSeconds + x / before.pixelsPerSecond;
            const double endAnchor = after.visibleStartSeconds + x / after.pixelsPerSecond;
            if (!check(std::abs(startAnchor - endAnchor) < 1.0e-9, "zoom anchor drifted"))
                return false;
        }
        last = Probe::capture(live, scale);
        reference.restoreViewportState(live.viewportState());
        if (!check(samePixels(last, Probe::capture(reference, scale)), "gesture frame differs from fresh current camera"))
            return false;

        if (after.visibleStartSeconds == 0.0 && x * 2 / after.pixelsPerSecond > placement.timelineEndSeconds()) {
            sawGlobal = true;
            if (!check(Probe::markersVisible(live, *snapshot, scale, notesPrimary), "newly exposed waveform, F0 or note is missing"))
                return false;
        }
    }

    Probe::endGesture(live);
    const int staticRasters = Probe::staticRasters(live);
    const int contentRasters = Probe::contentRasters(live);
    const auto settled = Probe::capture(live, scale);
    if (!(check(sawGlobal, "zoom trajectory never exposed the entire clip")
        && check(samePixels(last, settled), "first settled frame differs from the last gesture frame")
        && check(Probe::staticRasters(live) == staticRasters && Probe::contentRasters(live) == contentRasters,
                 "ending a presented gesture rebuilt retained surfaces")))
        return false;

    auto detail = initial;
    const double markerTime = PianoRollTimeMap(placement, *snapshot->timeGrid,
                                               Probe::viewMapper(live)).sourceToTimeline(32.0);
    detail.camera.visibleStartSeconds = markerTime - x / detail.camera.pixelsPerSecond;
    live.restoreViewportState(detail);
    Probe::capture(live, scale);
    Probe::zoom(live, x, 100.0);
    const auto deep = live.timelineCamera();
    if (!check(deep.pixelsPerSecond == 10000.0, "zoom gesture did not reach the deep limit")
        || !check(std::abs(deep.visibleStartSeconds + x / deep.pixelsPerSecond - markerTime) < 1.0e-9,
                  "deep zoom moved the anchor"))
        return false;
    const auto deepFrame = Probe::capture(live, scale);
    reference.restoreViewportState(live.viewportState());
    if (!check(Probe::markersVisible(live, *snapshot, scale, notesPrimary),
               "deep zoom lost the notes, F0 or waveform")
        || !check(samePixels(deepFrame, Probe::capture(reference, scale)),
                  "deep zoom differs from a fresh current-camera render"))
        return false;

    detail = live.viewportState();
    detail.camera.visibleStartSeconds += 8.0 / deep.pixelsPerSecond;
    live.restoreViewportState(detail);
    reference.restoreViewportState(detail);
    return check(samePixels(Probe::capture(live, scale), Probe::capture(reference, scale)),
                 "deep zoom pan differs from a fresh current-camera render");
}

// ── Phase 2 折疊工具組的生產佈局鏡像（與 ToolSelectionBar 建構邏輯一致） ──
// OpenDyne 下 Pitch 組（group 1）與 Draw 組（group 2）的連續成員折疊成單一
// group button cell，其餘工具各佔一個 cell；組間插一條分隔線佔位。
int toolBarGroupOf(ToolId tool, bool openDyne)
{
    if (openDyne) {
        switch (tool) {
            case ToolId::Select:
            case ToolId::Scissors:        return 0;
            case ToolId::Pitch:
            case ToolId::PitchModulation:
            case ToolId::PitchDrift:
            case ToolId::PitchTransition: return 1;
            case ToolId::DrawNote:
            case ToolId::LineAnchor:
            case ToolId::HandDraw:
            case ToolId::Eraser:          return 2;
            default:                      return 3;
        }
    }
    switch (tool) {
        case ToolId::Select:    return 0;
        case ToolId::TimeTool:  return 2;
        default:                return 1;
    }
}

bool isFoldBarGroup(int group, bool openDyne)
{
    return openDyne ? (group == 1 || group == 2) : (group == 1);
}

struct ToolBarCellMirror {
    int group = 0;
    std::vector<std::pair<ToolId, juce::String>> members;  // tool + 選單名稱
    juce::Point<int> position;
};

// 折行佈局的完整鏡像：同組連續成員合併、組間 sepStep 分隔線偏移、寬度不足折行。
template <typename Entry>
std::vector<ToolBarCellMirror> layoutToolBarCells(
    const std::vector<Entry>& entries, bool openDyne, int ownerWidth)
{
    constexpr int pad = 6;
    constexpr int size = 32;
    constexpr int gap = 4;
    constexpr int separatorWidth = 2;
    const int unit = size + gap;
    const int sepStep = separatorWidth + gap;
    const int availWidth = std::max(ownerWidth - 2 * pad + gap, unit);
    std::vector<ToolBarCellMirror> cells;
    for (const auto& entry : entries) {
        const int group = toolBarGroupOf(entry.tool, openDyne);
        if (isFoldBarGroup(group, openDyne) && !cells.empty() && cells.back().group == group)
            cells.back().members.push_back({entry.tool, entry.name});
        else
            cells.push_back({group, {{entry.tool, entry.name}}, {}});
    }
    int x = pad;
    int y = pad;
    int prevGroup = -1;
    for (auto& cell : cells) {
        const bool needSeparator = prevGroup >= 0 && cell.group != prevGroup;
        const int itemWidth = needSeparator ? sepStep + size : size;
        if (x + itemWidth > pad + availWidth) {
            x = pad;
            y += unit;
        }
        if (needSeparator)
            x += sepStep;
        prevGroup = cell.group;
        cell.position = {x, y};
        x += unit;
    }
    return cells;
}

// 組 cell 代表的子工具（生產 resolveGroupTool 的鏡像）。
ToolId mirrorDisplayTool(const ToolBarCellMirror& cell, bool pitchGroup,
                         bool openDyne, ToolId rememberedPitch,
                         const std::optional<ToolId>& rememberedDraw)
{
    const auto contains = [&cell](ToolId tool) {
        return std::any_of(cell.members.begin(), cell.members.end(),
                           [tool](const auto& m) { return m.first == tool; });
    };
    if (pitchGroup) {
        if (contains(rememberedPitch))
            return rememberedPitch;
        if (contains(ToolId::Pitch))
            return ToolId::Pitch;
    } else {
        if (rememberedDraw.has_value() && contains(*rememberedDraw))
            return *rememberedDraw;
        if (!openDyne && contains(ToolId::DrawNote))
            return ToolId::DrawNote;
        if (contains(ToolId::HandDraw))
            return ToolId::HandDraw;
    }
    return cell.members.empty() ? ToolId::Select : cell.members.front().first;
}

bool verifyToolSelectionBar()
{
    const auto fail = [](const char* message) {
        std::fprintf(stderr, "Tool selection bar: %s\n", message);
        return false;
    };
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    // mix off：Draw 組僅 HandDraw/Eraser 兩成員，覆蓋最嚴格的折疊假設。
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::NotesPrimary);
    roll.setExperimentalFeaturesEnabled(true);
    const auto popup = [&] { return roll.findChildWithID("pianoRollToolSelectionBar"); };
    const auto event = [](juce::Component& target, juce::Point<int> position, juce::Point<int> down,
                          int modifiers) {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position.toFloat(),
            juce::ModifierKeys(modifiers), 0, 0, 0, 0, 0, &target, &target, now, down.toFloat(), now, 1,
            position != down);
    };
    constexpr auto right = juce::ModifierKeys::rightButtonModifier;
    constexpr auto left = juce::ModifierKeys::leftButtonModifier;

    constexpr int barPad = 6;
    constexpr int buttonSize = 32;
    constexpr int unit = 36;   // size + gap
    constexpr int sepStep = 6; // separatorWidth + gap

    const auto entryNameFor = [&](ToolId tool) {
        for (const auto& entry : Probe::menuEntries(roll))
            if (entry.tool == tool)
                return entry.name;
        return juce::String{};
    };
    // 折疊 bar 的子件為 group cell 或單一工具 button；DisplayTool 由記憶值決定。
    // cell 依 position 排序後按 child 順序驗證。
    const auto cellButtonAt = [&](juce::Component& bar, int index) -> juce::Button* {
        return dynamic_cast<juce::Button*>(bar.getChildComponent(index));
    };
    const auto cellForTool = [&](juce::Component& bar, const std::vector<ToolBarCellMirror>& cells,
                                 ToolId memberTool) -> std::pair<juce::Button*, const ToolBarCellMirror*> {
        for (std::size_t i = 0; i < cells.size(); ++i) {
            const auto& cell = cells[i];
            if (!std::any_of(cell.members.begin(), cell.members.end(),
                             [memberTool](const auto& m) { return m.first == memberTool; }))
                continue;
            return { cellButtonAt(bar, static_cast<int>(i)), &cell };
        }
        return { nullptr, nullptr };
    };
    const auto pointOver = [&](juce::Button& button) {
        return roll.getLocalPoint(&button, button.getLocalBounds().getCentre());
    };
    const auto leftClick = [&](juce::Button& button, juce::Point<int> local) {
        const auto click = event(button, local, local, left);
        juce::Component& asComponent = button; // Button::mouseDown/mouseUp 為 protected，經 Component 派送
        asComponent.mouseDown(click);
        asComponent.mouseUp(click);
    };
    const auto openBar = [&](juce::Point<int> position) {
        Probe::toolbarMouseDown(roll, event(roll, position, position, right));
    };
    const auto pumpMenus = [] {
        for (int i = 0; i < 20; ++i) {
            if (juce::ModalComponentManager::getInstance()->getNumModalComponents() > 0)
                return;
            juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
        }
    };

    // ── 1. 空內容開啟：popup 精確在游標位置；Pitch/Draw 組折疊成單一 cell，
    //      子件數 == cell 數（而非 entry 數），位置與分隔線佔位同生產佈局。 ──
    const juce::Point<int> start{200, 200};
    openBar(start);
    auto* bar = popup();
    const auto entries = Probe::menuEntries(roll);
    if (bar == nullptr || bar->getPosition() != start)
        return fail("right press did not open the OpenDyne tool bar at the cursor");
    const bool openDyne = true;
    auto cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    if (cells.size() >= entries.size())
        return fail("the folding model never folds the pitch or draw group");
    if (bar->getNumChildComponents() != static_cast<int>(cells.size()))
        return fail("folded bar child count must match the folded cell count");
    // 分別驗證組 cell 成員數：Pitch 4 項折 1 格，Draw 2 項（mix off 無 DrawNote/LineAnchor）折 1 格。
    const auto membersOf = [&](int group) -> const ToolBarCellMirror* {
        for (const auto& cell : cells)
            if (cell.group == group)
                return &cell;
        return nullptr;
    };
    if (membersOf(1) == nullptr || membersOf(1)->members.size() != 4
        || membersOf(2) == nullptr || membersOf(2)->members.size() != 2)
        return fail("pitch and draw groups do not fold into single cells");
    // cell 順序、位置、尺寸與 tooltip（displayTool 初始為 Pitch / HandDraw）。
    const auto expectedTooltip = [&](const ToolBarCellMirror& cell, ToolId display) {
        for (const auto& member : cell.members)
            if (member.first == display)
                return member.second;
        return juce::String{};
    };
    for (std::size_t i = 0; i < cells.size(); ++i) {
        auto* button = cellButtonAt(*bar, static_cast<int>(i));
        if (button == nullptr || button->getPosition() != cells[i].position
            || button->getWidth() != buttonSize || button->getHeight() != buttonSize)
            return fail("folded cell order, position or size mismatches the production layout");
        const bool pitchGroup = cells[i].group == 1;
        const auto display = mirrorDisplayTool(cells[i], pitchGroup, openDyne,
                                               Probe::rememberedPitchTool(roll),
                                               Probe::rememberedDrawTool(roll));
        const auto name = expectedTooltip(cells[i], display);
        if (name.isEmpty() || (button->getTooltip() != name
            && !button->getTooltip().startsWith(name + "\n")))
            return fail("a folded cell does not display its remembered sub-tool");
        if (dynamic_cast<juce::TextButton*>(button) != nullptr)
            return fail("empty content must not show a Reset button");
    }
    // 初始 display：Pitch 組記憶預設 Pitch；Draw 組無記憶時 OpenDyne 預設 HandDraw。
    auto [pitchCellBtn, pitchCell] = cellForTool(*bar, cells, ToolId::Pitch);
    auto [drawCellBtn, drawCell] = cellForTool(*bar, cells, ToolId::HandDraw);
    if (pitchCellBtn == nullptr || drawCellBtn == nullptr
        || !pitchCellBtn->getTooltip().startsWith(entryNameFor(ToolId::Pitch))
        || !drawCellBtn->getTooltip().startsWith(entryNameFor(ToolId::HandDraw)))
        return fail("initial cells do not display the pitch / hand-draw defaults");
    // 間距契約：同一行內 cell 間距為 unit；換組處為 unit + sepStep（分隔線佔位）。
    bool sawInRowGroupBoundary = false;
    for (std::size_t i = 1; i < cells.size(); ++i) {
        const auto delta = cells[i].position - cells[i - 1].position;
        if (delta.y != 0)
            continue;
        const bool boundary = cells[i].group != cells[i - 1].group;
        if (boundary && delta.x != unit + sepStep)
            return fail("group boundary spacing lacks the vertical separator step");
        if (!boundary && delta.x != unit)
            return fail("in-group spacing breaks the unit contract");
        if (boundary)
            sawInRowGroupBoundary = true;
    }
    if (!sawInRowGroupBoundary)
        return fail("no in-row group boundary exists for a vertical separator");
    // 條寬取最長行實際內容寬而非整個視口寬，保證 clamp 後游標仍落在按鈕上。
    if (bar->getWidth() >= roll.getWidth())
        return fail("folded bar width must fit the content row, not the whole viewport");

    // ── 2. 右鍵拖曳釋放選中記憶的子工具：先在 Pitch cell 上懸停高亮但不選，
    //      移到 Draw cell 後釋放 → 選中 HandDraw（當時 display），bar 關閉。 ──
    auto position = pointOver(*pitchCellBtn);
    Probe::toolbarMouseDrag(roll, event(roll, position, start, right));
    if (pitchCellBtn->getState() != juce::Button::buttonOver || Probe::selectedTool(roll) != ToolId::Select)
        return fail("right drag did not highlight the pitch cell without selecting");
    position = pointOver(*drawCellBtn);
    Probe::toolbarMouseDrag(roll, event(roll, position, start, right));
    if (drawCellBtn->getState() != juce::Button::buttonOver
        || pitchCellBtn->getState() == juce::Button::buttonOver)
        return fail("highlight did not follow the right drag across cells");
    Probe::toolbarMouseUp(roll, event(roll, position, start, right));
    if (popup() != nullptr || Probe::selectedTool(roll) != ToolId::HandDraw)
        return fail("right release on the draw cell did not select the remembered HandDraw and close");
    if (!Probe::rememberedDrawTool(roll).has_value() || *Probe::rememberedDrawTool(roll) != ToolId::HandDraw)
        return fail("setCurrentTool did not record HandDraw as the remembered draw sub-tool");

    // ── 3. setCurrentTool() 更新記憶子工具：重建 bar 後 cell 顯示新記憶。 ──
    Probe::setCurrentTool(roll, ToolId::PitchModulation);
    if (Probe::rememberedPitchTool(roll) != ToolId::PitchModulation)
        return fail("setCurrentTool did not record the pitch sub-tool");
    Probe::setCurrentTool(roll, ToolId::Eraser);
    if (!Probe::rememberedDrawTool(roll).has_value() || *Probe::rememberedDrawTool(roll) != ToolId::Eraser)
        return fail("setCurrentTool did not record Eraser as the remembered draw sub-tool");
    Probe::setCurrentTool(roll, ToolId::Select);
    openBar(start);
    bar = popup();
    if (bar == nullptr)
        return fail("the bar did not reopen");
    cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    std::tie(pitchCellBtn, pitchCell) = cellForTool(*bar, cells, ToolId::Pitch);
    std::tie(drawCellBtn, drawCell) = cellForTool(*bar, cells, ToolId::HandDraw);
    if (pitchCellBtn == nullptr || drawCellBtn == nullptr
        || !pitchCellBtn->getTooltip().startsWith(entryNameFor(ToolId::PitchModulation))
        || !drawCellBtn->getTooltip().startsWith(entryNameFor(ToolId::Eraser)))
        return fail("rebuilt cells do not display the remembered modulation / eraser sub-tools");
    // 非活動組 cell 左鍵主區：直接切換到記憶的子工具（PitchModulation）並關閉。
    leftClick(*pitchCellBtn, pitchCellBtn->getLocalBounds().getCentre());
    if (popup() != nullptr || Probe::selectedTool(roll) != ToolId::PitchModulation)
        return fail("left-clicking an inactive pitch cell did not quick-switch to the remembered sub-tool");

    // ── 4. badge 不再是獨立熱區：Melodyne 式互動下點擊（含角落箭頭區）一律啟用
    //      記憶的子工具並關閉，絕不彈出 modal 選單；子工具挑選全由 hover flyout 負責。 ──
    openBar(start);
    bar = popup();
    cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    std::tie(pitchCellBtn, pitchCell) = cellForTool(*bar, cells, ToolId::Pitch);
    if (pitchCellBtn == nullptr)
        return fail("the pitch cell is missing for the badge click test");
    leftClick(*pitchCellBtn, {pitchCellBtn->getWidth() - 3, pitchCellBtn->getHeight() - 3});
    if (popup() != nullptr || Probe::selectedTool(roll) != ToolId::PitchModulation)
        return fail("clicking the corner badge did not quick-select the remembered sub-tool");
    pumpMenus();
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the group button must never open a modal menu");

    // ── 5. 右鍵拖曳停駐開啟 icon flyout：60ms 去抖後 Pitch 組的四個子工具直排展開，
    //      bar 保持開啟且無 modal；拖入 flyout 釋放選中懸停的子工具，一切收乾淨。 ──
    openBar(start);
    bar = popup();
    cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    std::tie(pitchCellBtn, pitchCell) = cellForTool(*bar, cells, ToolId::Pitch);
    if (pitchCellBtn == nullptr)
        return fail("the pitch cell is missing for the hover flyout test");
    position = pointOver(*pitchCellBtn);
    Probe::toolbarMouseDrag(roll, event(roll, position, start, right));
    const auto flyout = [&]() -> juce::Component* { return roll.findChildWithID("pianoRollToolGroupFlyout"); };
    if (flyout() != nullptr)
        return fail("the hover flyout opened before the debounce elapsed");
    juce::Thread::sleep(120);
    for (int i = 0; i < 30 && flyout() == nullptr; ++i)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(20);
    auto* groupFlyout = flyout();
    if (groupFlyout == nullptr || popup() != bar)
        return fail("hovering the pitch cell did not open the icon flyout while keeping the bar");
    pumpMenus();
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the icon flyout must not be a modal menu");
    if (groupFlyout->getNumChildComponents() != 4)
        return fail("the pitch flyout does not list the four pitch sub-tools");
    // flyout 貼齊錨點按鈕下方（owner 座標），使用中子工具高亮。
    const auto anchorInOwner = pitchCellBtn->getBounds() + bar->getPosition();
    if (groupFlyout->getX() != anchorInOwner.getX() || groupFlyout->getY() != anchorInOwner.getBottom() + 2)
        return fail("the flyout is not anchored below the pitch cell");
    juce::Button* flyoutTransition = nullptr;
    for (auto* child : groupFlyout->getChildren())
        if (auto* b = dynamic_cast<juce::Button*>(child)) {
            if (b->getTooltip().startsWith(entryNameFor(ToolId::PitchModulation))
                && !b->getToggleState())
                return fail("the flyout does not highlight the active pitch sub-tool");
            if (b->getTooltip().startsWith(entryNameFor(ToolId::PitchTransition)))
                flyoutTransition = b;
        }
    if (flyoutTransition == nullptr)
        return fail("Pitch Transition is missing from the icon flyout");
    // 拖入 flyout：子工具按鈕高亮，釋放後選中 PitchTransition 且 bar 與 flyout 一併收乾淨。
    const auto overFlyoutItem = roll.getLocalPoint(flyoutTransition,
                                                   flyoutTransition->getLocalBounds().getCentre());
    Probe::toolbarMouseDrag(roll, event(roll, overFlyoutItem, start, right));
    if (flyoutTransition->getState() != juce::Button::buttonOver)
        return fail("right drag did not highlight the flyout sub-tool");
    Probe::toolbarMouseUp(roll, event(roll, overFlyoutItem, start, right));
    if (popup() != nullptr || flyout() != nullptr || Probe::selectedTool(roll) != ToolId::PitchTransition)
        return fail("right release on the flyout did not select PitchTransition and close everything");
    if (Probe::rememberedPitchTool(roll) != ToolId::PitchTransition)
        return fail("the flyout selection did not become the remembered pitch sub-tool");

    // ── 5b. 已活動組 cell 點擊：同樣直接啟用記憶子工具並關閉（無選單、無 flyout）。 ──
    openBar(start);
    bar = popup();
    cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    std::tie(pitchCellBtn, pitchCell) = cellForTool(*bar, cells, ToolId::Pitch);
    if (pitchCellBtn == nullptr || !pitchCellBtn->getToggleState())
        return fail("the active pitch cell is missing or not toggled on");
    leftClick(*pitchCellBtn, pitchCellBtn->getLocalBounds().getCentre());
    if (popup() != nullptr || Probe::selectedTool(roll) != ToolId::PitchTransition)
        return fail("clicking the already-active group did not re-select the remembered tool and close");
    pumpMenus();
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the active group click must never open a modal menu");
    // 復原下游小節的固定前提：右鍵點擊前使用中工具為 PitchModulation（舊 modal 版測試的不變量）。
    Probe::setCurrentTool(roll, ToolId::PitchModulation);

    // ── 6. 邊緣 clamp：popup 不超出視口、寬度取最長行；靜止右鍵不選中按鈕。 ──
    const juce::Point<int> edge{982, 577};
    openBar(edge);
    Probe::toolbarMouseUp(roll, event(roll, edge, edge, right));
    bar = popup();
    if (bar == nullptr)
        return fail("right-clicking near the edge did not open the bar");
    if (bar->getPosition() == edge || bar->getRight() > roll.getWidth()
        || bar->getBottom() > roll.getHeight()
        || bar->getX() != roll.getWidth() - bar->getWidth()
        || bar->getY() != roll.getHeight() - bar->getHeight())
        return fail("the clamped popup must stay inside the viewport at the cursor's corner");
    if (Probe::selectedTool(roll) != ToolId::PitchModulation)
        return fail("a stationary right-click selected a button under the clamped popup");

    // ── 7. 拖出界外釋放保持開啟，Escape 關閉；界外左鍵點擊關閉。 ──
    const juce::Point<int> outside{100, 140};
    openBar(start);
    Probe::toolbarMouseDrag(roll, event(roll, outside, start, right));
    Probe::toolbarMouseUp(roll, event(roll, outside, start, right));
    if (popup() == nullptr || Probe::selectedTool(roll) != ToolId::PitchModulation || !Probe::toolbarEscape(roll)
        || popup() != nullptr)
        return fail("outside release did not leave the bar open until Escape");
    openBar(start);
    Probe::toolbarMouseUp(roll, event(roll, start, start, right));
    const auto outsideClick = event(roll, outside, outside, left);
    Probe::toolbarMouseDown(roll, outsideClick);
    Probe::toolbarMouseUp(roll, outsideClick);
    if (popup() != nullptr)
        return fail("clicking outside did not dismiss");

    // ── 8. 記憶子工具的右鍵釋放路徑：記 PitchTransition 後釋放於 pitch cell
    //      直接選中它（即便已開啟的 bar 是舊 display，釋放按記憶值選取）。 ──
    Probe::setCurrentTool(roll, ToolId::PitchTransition);
    if (!Probe::hasMenuTool(roll, ToolId::PitchTransition))
        return fail("Pitch Transition is missing from the shared tool menu");
    Probe::setCurrentTool(roll, ToolId::Select);
    openBar(start);
    bar = popup();
    cells = layoutToolBarCells(entries, openDyne, roll.getWidth());
    std::tie(pitchCellBtn, pitchCell) = cellForTool(*bar, cells, ToolId::Pitch);
    if (pitchCellBtn == nullptr || !pitchCellBtn->getTooltip().startsWith(entryNameFor(ToolId::PitchTransition)))
        return fail("the pitch cell does not display the remembered Pitch Transition");
    position = pointOver(*pitchCellBtn);
    Probe::toolbarMouseDrag(roll, event(roll, position, start, right));
    Probe::toolbarMouseUp(roll, event(roll, position, start, right));
    if (popup() != nullptr || Probe::selectedTool(roll) != ToolId::PitchTransition)
        return fail("right release on the pitch cell did not select the remembered Pitch Transition");
    std::puts("Tool selection bar: folded pitch/draw cells with separator spacing, accurate cursor positioning, "
              "right-drag release selects the remembered sub-tool, badge/active-group clicks dismiss and open the menu, "
              "remembered sub-tools follow setCurrentTool, clamping, Escape and outside dismissal.");
    return true;
}

// 右鍵音符時工具條底部多一行單一「Reset ▸」按鈕（寬 96、與圖示同高），點擊關閉工具條並
// 就地彈出 reset 選單；「Reset Drawn Pitch」經 resetNotes 清除音符幀區內的手工段並重建
// NoteBased，音符外手工段保留，音符屬性不變。
bool verifyNoteResetControls()
{
    using Source = PitchCorrectionSegment::Source;
    const auto fail = [](const char* message) {
        std::fprintf(stderr, "Note reset controls: %s\n", message);
        return false;
    };
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<PitchCurve>();
    curve->setHopSize(1);
    curve->setSampleRate(100.0);
    curve->setOriginalF0(std::vector<float>(400, 220.0f));
    // 音符幀區內的手繪段（Reset Drawn Pitch 必須清除）與幀區外的線錨段（必須保留）。
    curve->setManualCorrectionRange(60, 90, std::vector<float>(30, 420.0f), Source::HandDraw);
    curve->setManualCorrectionRange(250, 280, std::vector<float>(30, 440.0f), Source::LineAnchor);
    clip->applyPitchCurve(std::move(curve));
    Note note;
    note.startTime = 0.5;
    note.endTime = 1.5;
    note.pitch = note.originalPitch = 220.0f;
    clip->applyNotes({note});
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, 2 * 44100);
    audio->clear();
    clip->applyAudioBuffer(audio, 44100.0);
    // source window 未經 import 流程時預設只有毫秒級長度：顯式安裝涵蓋
    // 0–2s 的 identity TimeGrid，source↔timeline 映射才能覆蓋音符範圍。
    clip->applyTimeGrid(TimeGridSnapshot::makeIdentity(2.0));
    const auto baseline = processor.getContentSnapshot(key);
    if (baseline == nullptr)
        return fail("processor did not expose the edited content snapshot");

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::Mix);
    roll.setExperimentalFeaturesEnabled(true);
    roll.setProcessor(&processor);
    roll.setContentCommands(processor.getContentCommands());
    roll.setReadContentSnapshot([&](ContentKey requested) {
        return requested == key ? processor.getContentSnapshot(key) : nullptr;
    });
    const ContentTimelineProjection placement{0.0, 2.0, 0.0, 2.0};
    roll.setEditedContentAndProjection(key, baseline->pitchCurve, baseline->audioBuffer,
                                       baseline->audioSampleRate, placement);
    auto view = roll.viewportState();
    view.camera.visibleStartSeconds = 0.0;
    view.camera.pixelsPerSecond = 200.0;
    view.pixelsPerSemitone = 18.0f;
    // 讓 220 Hz 音符落在內容區中間附近，確保右鍵點能命中音符。
    // midiToY = (maxMidi - midi) * pps - vso；maxMidi 預設 108，目標 y≈300。
    view.verticalScrollOffset = 18.0f * (108.0f - 56.5f) - 300.0f;
    roll.restoreViewportState(view);

    const auto popup = [&] { return roll.findChildWithID("pianoRollToolSelectionBar"); };
    const auto event = [](juce::Component& target, juce::Point<int> position, juce::Point<int> down,
                          int modifiers) {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position.toFloat(),
            juce::ModifierKeys(modifiers), 0, 0, 0, 0, 0, &target, &target, now, down.toFloat(), now, 1,
            position != down);
    };
    constexpr auto right = juce::ModifierKeys::rightButtonModifier;
    constexpr auto left = juce::ModifierKeys::leftButtonModifier;

    // 右鍵點在音符範圍（0.5s–1.5s）內、時間軸內容區，noteResetTarget 才能命中該音符。
    // y 需落在音符的 vertical band 內（音符 pitch 高度 ± 半音高）。
    const juce::Point<int> onNote{200, 330};
    const auto target = Probe::resetTarget(roll, onNote);
    if (target.positions.size() != 1 || target.key != key)
        return fail("right-pressing a note did not resolve the reset target");
    Probe::toolbarMouseDown(roll, event(roll, onNote, onNote, right));
    Probe::toolbarMouseUp(roll, event(roll, onNote, onNote, right));
    auto* bar = popup();
    if (bar == nullptr)
        return fail("right-click on a note did not open the tool bar");
    // 分組折疊後的圖示 cell 數（非 entry 數）之外恰好只有一個 Reset ▸ 文字按鈕，
    // 寬 96、與圖示同高，位於最後一行。
    const auto cellCount = layoutToolBarCells(Probe::menuEntries(roll), roll.isOpenDyne(), roll.getWidth()).size();
    juce::TextButton* resetButton = nullptr;
    int textButtons = 0;
    for (auto* child : bar->getChildren())
        if (auto* text = dynamic_cast<juce::TextButton*>(child)) {
            ++textButtons;
            resetButton = text;
        }
    if (textButtons != 1 || resetButton == nullptr
        || static_cast<int>(bar->getNumChildComponents()) != static_cast<int>(cellCount) + 1)
        return fail("the note-targeted bar must add exactly one Reset button");
    // 標籤語言隨 LocalizationManager 語言狀態：斷言以生產端同一 LOC_RAW 展開為準。
    const auto resetLabel = juce::String(LOC_RAW("Reset")) + juce::String::fromUTF8(" \xE2\x96\xB8");
    if (resetButton->getButtonText() != resetLabel
        || resetButton->getWidth() != 96 || resetButton->getHeight() != 32
        || resetButton->getX() != 6)
        return fail("Reset button label or geometry is wrong");
    const auto iconBottom = [&] {
        int bottom = 0;
        for (auto* child : bar->getChildren())
            if (dynamic_cast<juce::TextButton*>(child) == nullptr)
                bottom = std::max(bottom, child->getBottom());
        return bottom;
    }();
    if (resetButton->getY() != iconBottom + 10 || resetButton->getBottom() != bar->getHeight() - 6)
        return fail("Reset button does not sit on its own padded bottom row");
    const auto resetFlyout = [&]() -> juce::Component* {
        return roll.findChildWithID("pianoRollResetFlyout");
    };
    // 點擊 Reset ▸：工具條保持開啟，ResetFlyout 展開於工具條旁（非 modal）。
    const auto centre = resetButton->getLocalBounds().getCentre();
    const auto click = event(*resetButton, centre, centre, left);
    const auto clickResetButton = [&] {
        juce::Component& resetAsComponent = *resetButton;
        resetAsComponent.mouseDown(click);
        resetAsComponent.mouseUp(click);
    };
    clickResetButton();
    if (popup() != bar)
        return fail("clicking Reset ▸ must keep the tool selection bar open");
    auto* flyout = resetFlyout();
    if (flyout == nullptr)
        return fail("clicking Reset ▸ did not open the ResetFlyout");
    // 派送數輪確認沒有任何非同步開啟的 modal 選單（ResetFlyout 必須是非 modal 元件）。
    for (int i = 0; i < 5; ++i)
        juce::MessageManager::getInstance()->runDispatchLoopUntil(10);
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the ResetFlyout must not be a modal menu");
    // 列數與項目清單一致（rowHeight 24 + 上下各 flyoutPad 4）。
    const auto entries = Probe::resetEntries();
    const auto drawnPitchIt = std::find_if(entries.begin(), entries.end(), [](const auto& entry) {
        return Probe::isDrawnPitchEntry(entry);
    });
    if (drawnPitchIt == entries.end()
        || drawnPitchIt->label != juce::String(LOC_RAW("Reset Drawn Pitch")))
        return fail("Reset Drawn Pitch is missing from the reset entries");
    const auto drawnPitchRow = static_cast<int>(drawnPitchIt - entries.begin());
    if (flyout->getHeight() != static_cast<int>(entries.size()) * 24 + 8)
        return fail("the ResetFlyout height does not match the reset entries");
    // 再點一次 Reset ▸：flyout 收起，工具條仍然開著。
    clickResetButton();
    if (resetFlyout() != nullptr || popup() != bar)
        return fail("clicking Reset ▸ again did not close the flyout while keeping the bar");
    // 重新展開，點擊「Reset Drawn Pitch」列：resetNotes 執行後連同工具條一併收乾淨。
    clickResetButton();
    flyout = resetFlyout();
    if (flyout == nullptr)
        return fail("the ResetFlyout did not reopen");
    const auto rowCentre = juce::Point<int>{flyout->getWidth() / 2, 4 + drawnPitchRow * 24 + 12};
    const auto rowClick = event(*flyout, rowCentre, rowCentre, left);
    flyout->mouseDown(rowClick);
    flyout->mouseUp(rowClick);
    if (resetFlyout() != nullptr || popup() != nullptr)
        return fail("clicking the Reset Drawn Pitch row did not close the flyout and the tool bar");

    // Reset Drawn Pitch：音符原樣（plan.changedPositions 為空）仍須提交並清除幀區內手工段。
    const auto result = processor.getContentSnapshot(key);
    if (result == baseline)
        return fail("Reset Drawn Pitch did not commit a new revision for unchanged notes");
    const auto& segments = result->pitchCurve->getCorrectionSegments();
    const auto manualAt = [&](int frame) {
        for (const auto& segment : segments)
            if (segment.startFrame <= frame && frame < segment.endFrame && isManualCorrectionSource(segment.source))
                return true;
        return false;
    };
    const auto noteBasedAt = [&](int frame) {
        for (const auto& segment : segments)
            if (segment.startFrame <= frame && frame < segment.endFrame && segment.source == Source::NoteBased
                && frame - segment.startFrame < static_cast<int>(segment.f0Data.size())
                && segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)] > 0.0f)
                return true;
        return false;
    };
    if (manualAt(70) || !manualAt(260))
        return fail("manual drawing inside the note survived or outside drawing was lost");
    if (!noteBasedAt(70))
        return fail("cleared frames were not rebuilt as NoteBased correction");
    if (result->notes.size() != 1 || result->notes[0].pitch != 220.0f
        || result->notes[0].startTime != 0.5 || result->notes[0].endTime != 1.5)
        return fail("Reset Drawn Pitch changed the note properties");
    std::puts("Note reset controls: Reset ▸ toggles the non-modal ResetFlyout without dismissing the bar, "
              "and Reset Drawn Pitch clears manual segments inside the note and rebuilds NoteBased.");
    return true;
}

bool verifyPitchTransitionGesture(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    const auto failed = [](const char* reason) {
        std::fprintf(stderr, "Pitch Transition: %s\n", reason);
        return false;
    };
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::NotesPrimary);
    auto state = InteractionState{};
    auto ctx = Probe::toolContext(roll);
    auto notes = snapshot->notes;
    notes.resize(3, notes.front());
    for (size_t i = 0; i < notes.size(); ++i) {
        notes[i].startTime = 14.0 + i;
        notes[i].endTime = 15.0 + i;
        notes[i].pitch = 440.0f;
    }
    const auto mapper = [&] {
        auto view = Probe::viewMapper(roll);
        return view;
    };
    const ContentTimelineProjection placement{0.0, 48.0, 0.0, 48.0};
    const auto timeline = F0Timeline::forCurve(*snapshot->pitchCurve);
    ctx.getState = [&]() -> InteractionState& { return state; };
    ctx.getNoteDraft = [&]() -> NoteInteractionDraft& { return state.noteDraft; };
    ctx.getCommittedNotes = [&]() -> const std::vector<Note>& { return notes; };
    ctx.getEditableContentSnapshot = [&] { return snapshot; };
    ctx.getActiveContentTimeGrid = [&] { return snapshot->timeGrid; };
    ctx.getContentProjection = [&] { return placement; };
    ctx.getF0Timeline = [&] { return timeline; };
    ctx.beginNoteDraft = [&] {
        auto mutableSnap = std::make_shared<EditableContentSnapshot>(*snapshot);
        mutableSnap->notes = notes;
        mutableSnap->noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(mutableSnap->notes));
        state.noteDraft.begin(std::move(mutableSnap));
    };
    ctx.clearNoteDraft = [&] { state.noteDraft.clear(); };
    ctx.planNoteCorrection = [](const EditableContentSnapshot& snap,
                                const std::vector<Note>& workingNotes,
                                const std::vector<F0FrameRange>& ranges,
                                const std::vector<NoteRangeSeconds>& noteRanges) {
        const auto idx = NoteIndex::build(workingNotes);
        return ContentEditCommands::planNoteCorrectionInRanges(snap, workingNotes, idx, ranges, noteRanges, 0.15f);
    };
    int commits = 0;
    ctx.commitNoteCorrectionPlan = [&](uint64_t, uint64_t, std::vector<Note> changed, const ContentCorrectionRangesPlan& plan) {
        if (plan.writes.empty() && plan.noteRanges.empty())
            return false;
        ++commits;
        notes = std::move(changed);
        return true;
    };
    auto view = roll.viewportState();
    view.camera.visibleStartSeconds = 13.0;
    view.camera.pixelsPerSecond = 250.0;
    view.verticalScrollOffset = mapper().freqToY(440.0f) - 320.0f;
    roll.restoreViewportState(view);
    const auto adjustedMapper = mapper();
    const PianoRollTimeMap adjustedMap(placement, *snapshot->timeGrid, adjustedMapper);
    const juce::Point<float> center{static_cast<float>(adjustedMap.sourceToX(15.0)),
        ctx.contentOriginY + mapper().freqToY(440.0f)};
    const auto event = [&](juce::Point<float> position, int clicks, bool dragged) {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
            juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0, &roll, &roll,
            now, center, now, clicks, dragged);
    };
    PianoRollToolHandler handler(std::move(ctx));
    handler.setTool(ToolId::PitchTransition);
    state.noteSelection.selectRange(0, 1, notes);
    handler.mouseMove(event(center, 1, false));
    if (!state.pitchTransitionHover)
        return failed("hovering at the boundary did not highlight it");
    handler.mouseDown(event(center, 1, false));
    handler.mouseUp(event(center, 1, false));
    if (commits != 0)
        return failed("a click committed");
    const auto above = center.translated(0, -40);
    handler.mouseDown(event(center, 1, false));
    handler.mouseDrag(event(above, 1, true));
    if (commits != 0 || !state.noteDraft.active)
        return failed("preview committed before mouse-up");
    handler.mouseUp(event(above, 1, true));
    if (commits != 1 || notes[0].outgoingTransitionSeconds <= 0.136
        || std::abs(notes[0].outgoingTransitionSeconds - notes[1].outgoingTransitionSeconds) > 1e-12
        || notes[2].outgoingTransitionSeconds != -1.0)
        return failed("vertical multi-select drag did not commit once");
    handler.mouseDown(event(center, 1, false));
    const auto below = center.translated(0, 150);
    handler.mouseDrag(event(below, 1, true));
    handler.mouseUp(event(below, 1, true));
    if (commits != 2 || notes[0].outgoingTransitionSeconds != 0.0)
        return failed("downward drag did not reach zero");
    handler.mouseDoubleClick(event(center, 2, false));
    if (commits != 3 || notes[0].outgoingTransitionSeconds != -1.0)
        return failed("double-click did not restore Auto");
    std::puts("Pitch Transition: hover, vertical multi-select, one commit on release, zero, and Auto.");
    return true;
}

bool verifyResizeWithDisjointTransition()
{
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    auto ctx = Probe::toolContext(roll);
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto& repository = *processor.getStandaloneContentRepository();
    const auto key = repository.createClip();
    auto* clip = repository.findClip(key);
    auto curve = std::make_shared<PitchCurve>();
    curve->replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    const int transitionFrame = 25;
    const int gapFrame = 46;
    const int resizedNoteFrame = 52;
    const float stalePitch = 900.0f;
    for (const int frame : {transitionFrame, gapFrame, resizedNoteFrame})
        curve->setManualCorrectionRange(frame, frame + 1, {stalePitch}, PitchCorrectionSegment::Source::NoteBased);
    clip->applyPitchCurve(std::move(curve));
    std::vector<Note> notes(3);
    auto& left = notes[0];
    auto& right = notes[1];
    left.endTime = 0.1;
    left.pitch = left.originalPitch = 220.0f;
    left.outgoingTransitionSeconds = 0.49;
    right.startTime = 0.5;
    right.endTime = 0.55;
    right.pitch = 330.0f;
    right.originalPitch = 220.0f;
    right.outgoingTransitionSeconds = 0.0;
    notes[2].startTime = 0.55;
    notes[2].endTime = 0.95;
    clip->applyNotes(std::move(notes));
    const auto grid = TimeGridSnapshot::makeIdentity(1.0);
    clip->applyTimeGrid(grid);
    auto snapshot = processor.getContentSnapshot(key);
    if (snapshot == nullptr || snapshot->pitchCurve == nullptr)
        return false;
    const auto timeline = F0Timeline::forCurve(*snapshot->pitchCurve);
    InteractionState state;
    state.noteSelection.setSingle(1, 3);
    const ContentTimelineProjection placement{0.0, 1.0, 0.0, 1.0};
    ctx.getState = [&]() -> InteractionState& { return state; };
    ctx.getCommittedNotes = [&]() -> const std::vector<Note>& { return snapshot->notes; };
    ctx.getEditableContentSnapshot = [&] { return snapshot; };
    ctx.getNotesRevision = [&] { return snapshot->notesRevision; };
    ctx.getContentProjection = [&] { return placement; };
    ctx.getActiveContentTimeGrid = [&] { return grid; };
    ctx.getF0Timeline = [&] { return timeline; };
    ctx.accessibilityModeEnabled = [] { return true; };
    const auto correctionAt = [](const PitchCurveSnapshot& committed, int frame) {
        float value = 0.0f;
        committed.forEachCorrectionF0Span(frame, frame + 1, [&](int, const float* data, int) {
            if (data != nullptr)
                value = *data;
        });
        return value;
    };
    for (const int frame : {transitionFrame, gapFrame, resizedNoteFrame}) {
        if (correctionAt(*snapshot->pitchCurve, frame) != stalePitch)
            return false;
    }
    const auto undoCount = processor.getUndoManager().size();
    ctx.commitNoteResize = [&](uint64_t revision, int index, NoteResizeEdge edge, double time,
                               double minDuration, juce::String description) {
        const auto edit = processor.resizePianoRollNote(
            key, index, edge, time, minDuration, revision, {}, std::move(description));
        if (edit.status != OpenTuneAudioProcessor::NoteResizeCommitStatus::Applied || !edit.pitchCurveEdited)
            return false;
        snapshot = processor.getContentSnapshot(key);
        return true;
    };
    PianoRollToolHandler handler(std::move(ctx));
    handler.keyPressed({juce::KeyPress::leftKey, juce::ModifierKeys::ctrlModifier, 0}, nullptr);
    if (processor.getUndoManager().size() != undoCount + 1 || snapshot == nullptr || snapshot->pitchCurve == nullptr) {
        std::fputs("Resize note was not committed as a single transaction\n", stderr);
        return false;
    }
    const auto transitionPitch = correctionAt(*snapshot->pitchCurve, transitionFrame);
    const auto resizedPitch = correctionAt(*snapshot->pitchCurve, resizedNoteFrame);
    if (transitionPitch <= 0.0f || transitionPitch == stalePitch
        || resizedPitch <= 0.0f || resizedPitch == stalePitch
        || correctionAt(*snapshot->pitchCurve, gapFrame) != stalePitch) {
        std::fputs("Resize note did not rewrite both disjoint ranges and preserve the gap\n", stderr);
        return false;
    }
    std::puts("Resize note commits both disjoint correction ranges together.");
    return true;
}

bool verifyVerticalZoom(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowPianoKeyboard(true);
    roll.setShowWaveform(false);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    const ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);

    constexpr float centreY = 340.0f;
    auto view = roll.viewportState();
    view.camera.visibleStartSeconds = 31.0;
    view.camera.pixelsPerSecond = 220.0;
    view.pixelsPerSemitone = 18.0f;
    const auto coords = Probe::viewMapper(roll);
    view.verticalScrollOffset = (coords.maxMidi - coords.freqToMidi(440.0f)) * view.pixelsPerSemitone - centreY;
    roll.restoreViewportState(view);
    Probe::zoomPitch(roll, centreY, 100.0f);
    const auto zoomed = roll.viewportState();
    const auto mapper = Probe::viewMapper(roll);
    Probe::capture(roll, 1.0f);
    const PianoRollTimeMap map(placement, *snapshot->timeGrid, mapper);
    const auto ink = Probe::contentSurfaceCopy(roll);
    if (zoomed.pixelsPerSemitone != 400.0f || std::abs(mapper.freqToY(440.0f) - centreY) > 0.01f
        || !Probe::visibleInk(ink, {map.sourceToX(32.0) - 3,
                                  Probe::rulerTop(roll) + static_cast<int>(centreY) - 3, 7, 7}, 1.0f)
        || !Probe::partiallyVisibleBlackKeyDrawn(roll))
    {
        std::fputs("Vertical zoom: max zoom, pitch anchor, F0 or keyboard failed\n", stderr);
        return false;
    }

    view = zoomed;
    view.verticalScrollOffset = -1000.0f;
    roll.restoreViewportState(view);
    if (roll.viewportState().verticalScrollOffset != 0.0f)
        return false;
    view.verticalScrollOffset = 1000000.0f;
    roll.restoreViewportState(view);
    if (roll.viewportState().verticalScrollOffset != Probe::maxPitchScroll(roll))
        return false;
    std::puts("Vertical zoom: 400 px/semitone, anchored F0 and keyboard, scroll clamped at both ends.");
    return true;
}

// ── F0 中心线几何期望（独立前向投影：帧 → source 时间 → 时间轴 → 屏幕 X；频率 → 纵向 Y） ──

struct PathElement
{
    juce::Path::Iterator::PathElementType type;
    float x1 = 0.0f, y1 = 0.0f;
};

std::vector<PathElement> pathElements(const juce::Path& path)
{
    std::vector<PathElement> elements;
    juce::Path::Iterator it(path);
    while (it.next())
        elements.push_back({it.elementType, it.x1, it.y1});
    return elements;
}

// 生产路径形状规格（appendLinearF0Path，逐帧折线）：多点段 = 起点 + 逐点 lineTo；
// 单点段 = ±0.01px 短横线（生产 ptPath）。X 为连续投影（double→float 一次落定）。
std::vector<PathElement> expectedCenterline(const std::vector<juce::Point<float>>& points)
{
    juce::Path path;
    if (points.size() == 1) {
        path.startNewSubPath(points.front().x - 0.01f, points.front().y);
        path.lineTo(points.front().x + 0.01f, points.front().y);
    } else {
        path.startNewSubPath(points.front().x, points.front().y);
        for (std::size_t i = 1; i < points.size(); ++i)
            path.lineTo(points[i].x, points[i].y);
    }
    return pathElements(path);
}

struct F0FixtureModel
{
    const std::vector<float>& original;
    const std::vector<PitchCorrectionSegment>& corrections;

    float originalAt(int frame) const { return original[static_cast<std::size_t>(frame)]; }
    float correctedAt(int frame) const
    {
        for (const auto& segment : corrections)
            if (frame >= segment.startFrame && frame < segment.endFrame)
                return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
        return 0.0f;
    }
    float effectiveAt(int frame) const
    {
        // 与生产 forEachEffectiveF0Span 同口径：修正段覆盖即取修正值，不看数值正负。
        for (const auto& segment : corrections)
            if (frame >= segment.startFrame && frame < segment.endFrame)
                return segment.f0Data[static_cast<std::size_t>(frame - segment.startFrame)];
        return originalAt(frame);
    }
};

using FreqAt = float (F0FixtureModel::*)(int) const;

// 素材自有扫描域：覆盖全部压力段，其余帧无声；压力段不贴生产可见窗口边界。
std::vector<std::pair<int, int>> voicedRuns(const F0FixtureModel& model, FreqAt freqAt)
{
    constexpr int scanFirst = 1900;
    constexpr int scanLast = 2200;
    std::vector<std::pair<int, int>> runs;
    int first = -1;
    for (int frame = scanFirst; frame < scanLast; ++frame) {
        const float hz = (model.*freqAt)(frame);
        const bool voiced = hz >= 20.0f && hz <= 2000.0f;   // 与生产 buildF0VisualSegments 同判据
        if (voiced && first < 0)
            first = frame;
        if (!voiced && first >= 0) {
            runs.push_back({first, frame - 1});
            first = -1;
        }
    }
    if (first >= 0)
        runs.push_back({first, scanLast - 1});
    return runs;
}

struct SegmentExpectation
{
    std::vector<juce::Point<float>> points;
    std::vector<PathElement> elements;
};

std::vector<SegmentExpectation> expectedSegments(const F0FixtureModel& model, FreqAt freqAt,
                                                 const F0Timeline& timeline,
                                                 const PianoRollTimeMap& map, const ViewMapper& mapper)
{
    std::vector<SegmentExpectation> segments;
    for (const auto& [firstFrame, lastFrame] : voicedRuns(model, freqAt)) {
        std::vector<juce::Point<float>> points;
        for (int frame = firstFrame; frame <= lastFrame; ++frame)
            points.push_back({static_cast<float>(map.sourceToXExact(timeline.timeAtFrame(frame))),
                              mapper.freqToY((model.*freqAt)(frame))});
        segments.push_back({points, expectedCenterline(points)});
    }
    return segments;
}

std::vector<std::vector<PathElement>> recordedSegments(PianoRollComponent& roll,
                                                       const PianoRollRenderer::ContentRenderItems& items)
{
    const auto strokes = Probe::captureF0Strokes(roll, items);
    std::vector<juce::Path> unique;
    for (const auto& stroke : strokes)
        if (unique.empty() || !(unique.back() == stroke))
            unique.push_back(stroke);   // 同段多遍描边（辉光/内辉光/主线）共用同一 Path
    std::vector<std::vector<PathElement>> segments;
    for (const auto& path : unique)
        segments.push_back(pathElements(path));
    return segments;
}

bool centerlineMatches(const std::vector<std::vector<PathElement>>& recorded,
                       const std::vector<std::vector<PathElement>>& expected)
{
    if (recorded.size() != expected.size()) {
        std::fprintf(stderr, "centerline segment count %zu != expected %zu\n",
                     recorded.size(), expected.size());
        return false;
    }
    constexpr float tolerance = 1.0e-4f;
    for (std::size_t segment = 0; segment < expected.size(); ++segment) {
        const auto& got = recorded[segment];
        const auto& want = expected[segment];
        if (got.size() != want.size()) {
            std::fprintf(stderr, "centerline segment %zu element count %zu != %zu\n",
                         segment, got.size(), want.size());
            return false;
        }
        for (std::size_t i = 0; i < want.size(); ++i) {
            if (got[i].type != want[i].type
                || std::abs(got[i].x1 - want[i].x1) > tolerance
                || std::abs(got[i].y1 - want[i].y1) > tolerance) {
                std::fprintf(stderr, "centerline segment %zu element %zu differs\n", segment, i);
                return false;
            }
        }
    }
    return true;
}

// 跨 camera 一致：纵向逐点相等（纵向尺寸不变），横向按 1.25× 精确缩放。
// X 容差 1e-3 覆盖连续投影 double→float 及加法结合次序的舍入噪声（≈几个 float ulp）。
bool crossCameraConsistent(const std::vector<std::vector<PathElement>>& base,
                           const std::vector<std::vector<PathElement>>& zoomed,
                           double ratio, int contentStartX)
{
    if (base.size() != zoomed.size()) {
        std::fprintf(stderr, "cross camera segment count %zu != %zu\n", base.size(), zoomed.size());
        return false;
    }
    constexpr float yTolerance = 1.0e-4f;
    constexpr double xTolerance = 1.0e-3;
    for (std::size_t segment = 0; segment < base.size(); ++segment) {
        if (base[segment].size() != zoomed[segment].size()) {
            std::fprintf(stderr, "cross camera segment %zu element count differs\n", segment);
            return false;
        }
        const auto& b = base[segment];
        const auto& z = zoomed[segment];
        // 单帧短横线：生产固定 ±0.01px 半宽不随缩放，比较中心 X 的缩放、Y 相等
        // 与半宽不变；多点段仍逐元素比较。
        if (b.size() == 2
            && std::abs(b[1].x1 - b[0].x1) <= 0.0201f
            && std::abs(b[1].y1 - b[0].y1) <= yTolerance) {
            const float baseMidX = 0.5f * (b[0].x1 + b[1].x1);
            const float zoomMidX = 0.5f * (z[0].x1 + z[1].x1);
            if (std::abs((zoomMidX - contentStartX) - ratio * (baseMidX - contentStartX)) > xTolerance
                || std::abs(z[0].y1 - b[0].y1) > yTolerance
                || std::abs(std::abs(z[1].x1 - z[0].x1) - std::abs(b[1].x1 - b[0].x1)) > yTolerance) {
                std::fprintf(stderr, "cross camera short line segment %zu differs\n", segment);
                return false;
            }
            continue;
        }
        for (std::size_t i = 0; i < b.size(); ++i) {
            if (b[i].type != z[i].type
                || std::abs(z[i].y1 - b[i].y1) > yTolerance
                || std::abs((z[i].x1 - contentStartX) - ratio * (b[i].x1 - contentStartX)) > xTolerance) {
                std::fprintf(stderr, "cross camera segment %zu element %zu differs\n", segment, i);
                return false;
            }
        }
    }
    return true;
}

int inkRowSpan(const juce::Image& layer, int x0, int x1, int y0, int y1)
{
    juce::Image::BitmapData pixels(layer, juce::Image::BitmapData::readOnly);
    int first = -1, last = -1;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x)
            if (pixels.getPixelColour(x, y).getAlpha() != 0) {
                if (first < 0)
                    first = y;
                last = y;
                break;
            }
    return first < 0 ? 0 : last - first + 1;
}

// 跨 camera 几何验收：同一音频、同一 F0 曲线、固定纵向，横向 1× 与 1.25×。
bool verifyF0ZoomGeometry(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                          AudioEditingScheme::Scheme scheme)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s F0 geometry: %s\n", name, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(scheme);
    roll.setShowWaveform(false);
    roll.setShowPianoKeyboard(!notesPrimary);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    const auto items = Probe::buildItems(roll);
    if (!check(!items.empty(), "content render item missing"))
        return false;

    const auto& curve = *snapshot->pitchCurve;
    const F0FixtureModel model{curve.getOriginalF0(), curve.getCorrectionSegments()};
    const F0Timeline timeline(curve.getHopSize(), curve.getSampleRate(), static_cast<int>(curve.size()));

    constexpr double basePixelsPerSecond = 220.0;
    constexpr double zoomRatio = 1.25;
    auto setCamera = [&](double pixelsPerSecond) {
        auto state = roll.viewportState();
        state.camera.visibleStartSeconds = 21.5;
        state.camera.pixelsPerSecond = pixelsPerSecond;
        state.pixelsPerSemitone = 18.0f;
        state.verticalScrollOffset = 300.0f;
        roll.restoreViewportState(state);
    };
    auto expectation = [&]() {
        const ViewMapper mapper = Probe::viewMapper(roll);
        const PianoRollTimeMap map(roll.activeContentProjection(), *snapshot->timeGrid, mapper);
        return std::make_tuple(
            expectedSegments(model, &F0FixtureModel::originalAt, timeline, map, mapper),
            expectedSegments(model, &F0FixtureModel::correctedAt, timeline, map, mapper),
            expectedSegments(model, &F0FixtureModel::effectiveAt, timeline, map, mapper));
    };
    auto elementsOf = [](const std::vector<SegmentExpectation>& segments) {
        std::vector<std::vector<PathElement>> out;
        for (const auto& segment : segments)
            out.push_back(segment.elements);
        return out;
    };

    setCamera(basePixelsPerSecond);
    const int contentStartX = Probe::contentStartX(roll);
    const auto [baseOriginal, baseCorrected, baseEffective] = expectation();

    // 素材自检：压缩段同列折返（相邻帧 X 差 < 1px 而纵向跳变最大）、展宽段宽列
    // 陡变、单帧断点、修正段间隙确实成立。
    if (!check(baseOriginal.size() == 3, "fixture should voice three original runs"))
        return false;
    const auto& runA = baseOriginal[0].points;
    int foldIndex = 0;
    float foldRise = 0.0f;
    for (std::size_t i = 1; i < runA.size(); ++i) {
        const float rise = std::abs(runA[i - 1].y - runA[i].y);
        if (std::abs(runA[i - 1].x - runA[i].x) < 1.0f && rise > foldRise) {
            foldIndex = static_cast<int>(i);
            foldRise = rise;
        }
    }
    if (!check(foldIndex > 0 && foldRise > 300.0f,
               "fixture should fold back inside one pixel column"))
        return false;
    bool steepWide = false;
    const auto& runB = baseOriginal[1].points;
    for (std::size_t i = 1; i < runB.size() && !steepWide; ++i)
        steepWide = runB[i].x - runB[i - 1].x >= 2.0f
            && std::abs(runB[i].y - runB[i - 1].y) > 150.0f;
    if (!check(steepWide, "fixture should carry a wide-column steep transition"))
        return false;
    if (!check(baseOriginal[2].points.size() == 1, "fixture should isolate a single voiced frame"))
        return false;
    if (!check(baseCorrected.size() == 2, "fixture should gap two correction spans"))
        return false;

    // 一次生产 drawContent pass 的 F0 描边顺序：原始曲线（OpenDyne 不画）在前，
    // 校正曲线（OpenDyne 即有效 F0）在后，两段中心线各自独立比对。
    const auto expectedStrokes = [&](const auto& original, const auto& corrected, const auto& effective) {
        std::vector<std::vector<PathElement>> expected;
        if (!notesPrimary)
            expected = elementsOf(original);
        const auto correctedExpected = elementsOf(notesPrimary ? effective : corrected);
        expected.insert(expected.end(), correctedExpected.begin(), correctedExpected.end());
        return expected;
    };

    const auto baseRecorded = recordedSegments(roll, items);
    if (!check(centerlineMatches(baseRecorded, expectedStrokes(baseOriginal, baseCorrected, baseEffective)),
               notesPrimary
                   ? "OpenDyne must not stroke a separate original curve"
                   : "original and corrected F0 centerlines diverge from per-frame forward projection"))
        return false;

    setCamera(basePixelsPerSecond * zoomRatio);
    const auto [zoomOriginal, zoomCorrected, zoomEffective] = expectation();
    const auto zoomRecorded = recordedSegments(roll, items);
    if (!check(centerlineMatches(zoomRecorded, expectedStrokes(zoomOriginal, zoomCorrected, zoomEffective)),
               "F0 centerline diverges at 1.25x camera"))
        return false;
    if (!check(crossCameraConsistent(baseRecorded, zoomRecorded, zoomRatio, contentStartX),
               "1.25x camera changed F0 vertical geometry or broke sequence"))
        return false;
    return true;
}

// 全绘 vs 窄条带：经生产 paint 全量栅格与生产条带补绘逐像素一致（含端部与陡变），
// 并用真实离屏遮罩独立断言同列折返着墨与修正段间隙空白。
bool verifyF0StripPixels(const std::shared_ptr<const EditableContentSnapshot>& snapshot,
                         AudioEditingScheme::Scheme scheme, float scale)
{
    const bool notesPrimary = scheme == AudioEditingScheme::Scheme::NotesPrimary;
    const char* name = notesPrimary ? "OpenDyne" : "OpenTune";
    const auto check = [=](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "%s scale %.2f F0 strip: %s\n", name, scale, message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setAudioEditingScheme(scheme);
    roll.setShowWaveform(false);
    roll.setShowPianoKeyboard(!notesPrimary);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([=](ContentKey requested) { return requested == key ? snapshot : nullptr; });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    const auto items = Probe::buildItems(roll);
    if (!check(!items.empty(), "content render item missing"))
        return false;

    auto state = roll.viewportState();
    state.camera.visibleStartSeconds = 21.5;
    state.camera.pixelsPerSecond = 220.0;
    state.pixelsPerSemitone = 18.0f;
    state.verticalScrollOffset = 300.0f;
    roll.restoreViewportState(state);

    Probe::capture(roll, scale);
    const auto full = Probe::contentSurfaceCopy(roll);
    const float renderScale = Probe::renderScale(roll);
    const int contentStartX = Probe::contentStartX(roll);
    const int contentTop = Probe::rulerTop(roll);
    const int contentHeight = Probe::contentHeight(roll);

    const auto& curve = *snapshot->pitchCurve;
    const F0FixtureModel model{curve.getOriginalF0(), curve.getCorrectionSegments()};
    const F0Timeline timeline(curve.getHopSize(), curve.getSampleRate(), static_cast<int>(curve.size()));
    const ViewMapper mapper = Probe::viewMapper(roll);
    const PianoRollTimeMap map(roll.activeContentProjection(), *snapshot->timeGrid, mapper);
    const auto originalRuns = expectedSegments(model, &F0FixtureModel::originalAt, timeline, map, mapper);
    const auto correctedRuns = expectedSegments(model, &F0FixtureModel::correctedAt, timeline, map, mapper);

    // 条带 1 从中部切入压缩段（折返峰、陡升、陡降与段末端在带内）；
    // 条带 2 从中部切入展宽段（陡升/陡降与段末端在带内）并覆盖单帧断点。
    const juce::Rectangle<int> strips[] = {
        {contentStartX + 120, contentTop, 32, contentHeight},
        {contentStartX + 360, contentTop, 60, contentHeight},
    };
    if (!check(originalRuns.size() == 3 && correctedRuns.size() == 2
               && originalRuns[0].points.front().x < strips[0].getX()
               && originalRuns[0].points.back().x > strips[0].getX()
               && originalRuns[0].points.back().x < strips[0].getRight()
               && originalRuns[1].points.front().x < strips[1].getX()
               && originalRuns[1].points.back().x > strips[1].getX()
               && originalRuns[1].points.back().x < strips[1].getRight()
               && originalRuns[2].points.front().x >= strips[1].getX()
               && originalRuns[2].points.front().x < strips[1].getRight(),
               "fixture runs no longer overlap the probe strips"))
        return false;

    // 比较基准是「全视口 rasterBounds、clip 到同一条带」的参考重绘，而非全绘
    // raster：JUCE 软件渲染器的渐变/纹理填充按扫描线从 clip 左缘定点累加，
    // 纹理采样对 clip 非位不变（实测 38 像素差、无 clip 几何差异），逐位比较
    // 全绘的前提不成立。参考与条带 pass 共享 clip 左缘，定点累加相位一致、
    // 相互抵消，剩下的差异就是渲染器可控制的几何/发射差异——这才是本条带
    // 重绘路径需要保证的不变式。
    const auto viewportLogical = juce::Rectangle<int>(0, 0, full.getWidth(), full.getHeight());
    for (const auto& logical : strips) {
        const auto physical = (logical.toFloat() * renderScale).getSmallestIntegerContainer();
        const auto rasterLogical = (physical.toFloat() / renderScale).getSmallestIntegerContainer();
        // 参考：全视口 band（与全绘相同的段发射/着色参考），clip 到同一条带。
        Probe::rasterContentStrip(roll, items, viewportLogical, physical);
        const auto reference = Probe::contentSurfaceCopy(roll);
        // 条带 pass：生产路径的窄 rasterBounds。
        Probe::rasterContentStrip(roll, items, rasterLogical, physical);
        const auto stripped = Probe::contentSurfaceCopy(roll);
        if (!check(samePixels(reference, stripped),
                   "dirty strip redraw differs from the clipped reference raster"))
            return false;
    }

    if (scale == 1.0f) {
        // 修正段间隙（含无声区）必须无墨迹。余量 6px 覆盖最大辉光描边半宽
        // （2.05+1.8=3.85 → 1.93px）加圆帽沿切向外扩与抗锯齿扩散。
        const int gapLeft = static_cast<int>(correctedRuns.back().points.back().x) + 6;
        const int gapRight = static_cast<int>(originalRuns[1].points.front().x) - 6;
        if (!check(gapRight > gapLeft && !Probe::visibleInk(full,
                       {gapLeft, contentTop, gapRight - gapLeft, contentHeight}, 1.0f),
                   "correction gap over silence must stay blank"))
            return false;
        // 原曲线同列折返：峰谷墨迹在同一像素列内贯通。
        if (!notesPrimary) {
            const auto& run = originalRuns[0].points;
            std::size_t foldIndex = 0;
            float foldRise = 0.0f;
            for (std::size_t i = 1; i < run.size(); ++i) {
                const float rise = std::abs(run[i - 1].y - run[i].y);
                if (std::abs(run[i - 1].x - run[i].x) < 1.0f && rise > foldRise) {
                    foldIndex = i;
                    foldRise = rise;
                }
            }
            const int foldLeft = static_cast<int>(
                juce::jmin(run[foldIndex - 1].x, run[foldIndex].x)) - 1;
            const int foldRight = static_cast<int>(
                juce::jmax(run[foldIndex - 1].x, run[foldIndex].x)) + 2;
            if (!check(foldRise > 300.0f
                       && inkRowSpan(full, foldLeft, foldRight, contentTop,
                                     contentTop + contentHeight) > 150,
                       "fold-back peak and valley must ink one column"))
                return false;
        }
    }
    return true;
}

// 置债时序（组件级）：placement 安装后按新投影置债；相机移出内容窗口清债、
// 回到内容内重置债；波形隐藏清债不置债。
bool verifyPreheatDebtTiming(const std::shared_ptr<const EditableContentSnapshot>& snapshot)
{
    auto check = [](bool ok, const char* message) {
        if (!ok)
            std::fprintf(stderr, "preheat debt timing: %s\n", message);
        return ok;
    };

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    const ContentKey key{DomainKind::StandaloneClip, 1};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    int snapshotReadCount = 0;
    roll.setReadContentSnapshot([&](ContentKey requested) {
        ++snapshotReadCount;
        return requested == key ? snapshot : nullptr;
    });

    // 首次冷导入：placement 安装完成后按新投影置债。
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "preheat debt arms after placement install"))
        return false;

    // 相机移出内容窗口：清残留债后按新窗口置债，窗口为空 → 无欠债。
    auto state = roll.viewportState();
    state.camera.visibleStartSeconds = 500.0;
    roll.restoreViewportState(state);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "off-screen camera clears preheat debt"))
        return false;

    // 相机回到内容内：重新置债。
    state.camera.visibleStartSeconds = 3.0;
    roll.restoreViewportState(state);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "on-screen camera re-arms preheat debt"))
        return false;

    // 波形隐藏（静止相机）：显示事件立即清债且不置债。
    roll.setShowWaveform(false);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "waveform hidden clears debt without camera change"))
        return false;

    // 波形重新显示（静止相机）：显示事件立即按当前窗口置债。
    roll.setShowWaveform(true);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "waveform shown re-arms debt without camera change"))
        return false;

    // 切 OpenDyne（静止相机）：blob 模式无 queryExactPeak 查询，清债不置债。
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::NotesPrimary);
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "OpenDyne switch clears debt without camera change"))
        return false;

    // 切回 OpenTune（静止相机）：重新置债，心跳不再消费旧债。
    roll.setAudioEditingScheme(AudioEditingScheme::Scheme::CorrectedF0Primary);
    if (!check(roll.getWaveformMipmapCache().hasPreheatDebt(),
               "OpenTune switch re-arms debt without camera change"))
        return false;

    // 全建后稳态：相机移动立即返回，零快照拷贝、无债。
    while (!roll.getWaveformMipmapCache().isComplete())
        roll.getWaveformMipmapCache().buildIncremental(8.0);
    snapshotReadCount = 0;
    state.camera.visibleStartSeconds = 5.0;
    roll.restoreViewportState(state);
    if (!check(snapshotReadCount == 0,
               "steady-state camera move reads no snapshots"))
        return false;
    if (!check(!roll.getWaveformMipmapCache().hasPreheatDebt(),
               "steady-state camera move leaves no debt"))
        return false;

    // WaveformQuery 探针按 pass 结算：条带 pass 的查询耗时随 pass 丢弃，
    // 连续平移后的首次缩放不把平移成本记进缩放帧。
    Probe::ensureSurfaces(roll);
    Probe::rasterWaveformFull(roll, Probe::buildItems(roll));
    if (!check(Probe::waveformQueryCount(roll) == 1,
               "full raster settles the waveform query probe"))
        return false;
    Probe::resetWaveformQueryProbe(roll);
    const auto stripLogical = roll.getTimelineViewportBounds().removeFromTop(100);
    const auto stripPhysical = (stripLogical.toFloat() * Probe::renderScale(roll))
        .getSmallestIntegerContainer();
    Probe::rasterWaveformStrip(roll, Probe::buildItems(roll), stripLogical, stripPhysical);
    if (!check(Probe::waveformQueryCount(roll) == 0,
               "strip pass neither records nor folds waveform query cost"))
        return false;
    Probe::rasterWaveformFull(roll, Probe::buildItems(roll));
    if (!check(Probe::waveformQueryCount(roll) == 1,
               "next full raster records exactly its own pass"))
        return false;

    // 条带后接空 items 全绘：无查询消费，pass 记录为零成本（防漏计时回归）。
    Probe::resetWaveformQueryProbe(roll);
    Probe::rasterWaveformFull(roll, {});
    if (!check(Probe::waveformQueryCount(roll) == 1
                   && Probe::waveformQueryTotalMs(roll) == 0.0,
               "empty full raster records a zero-cost pass"))
        return false;
    return true;
}

// 预热计划与渲染器像素端点一致（planWaveformPreheat，两个独立反例）：
// (a) 小数 placement 起点经取整列投影，预热窗口从渲染器首列查询端点开始；
// (b) 每列 127.5 样本时首列实际查询 [0,128) 消费 128，层级按列实际消费取值。
bool verifyWaveformPreheatColumnEndpoints()
{
    const auto identityGrid = TimeGridSnapshot::makeFromHandles(std::vector<TimeHandle>{
        {1, 0.0, 0.0, HandleKind::ClipStart, Confidence::Default},
        {2, 4.0, 4.0, HandleKind::ClipEnd, Confidence::Default}});
    if (!identityGrid)
        return false;

    // 反例 (a)：44.1kHz、100px/s、恒等网格、placement timeline 起点 1.004s +
    // clip-in 1s（时间跨度 3s，比例 1）。列界与渲染器同源（placement 硬裁，
    // 不外扩）：全绘列 [160, 460)，首列 xToSource(160)=0.996s → 43923（渲染器
    // 等价值，不是 planner 回声）；末列查询端点 xToSource(460)=3.996s → 176224。
    {
        const ContentTimelineProjection projection{1.004, 3.0, 1.0, 3.0};
        const auto plan = planWaveformPreheat(projection, *identityGrid, 44100.0,
                                              0.0, 100.0, 60, 1000);
        if (!plan.valid)
            return false;
        if (plan.startSample != 43923)
            return false;
        if (plan.endSampleExclusive != 176224)
            return false;
    }

    // 反例 (b)：每列 127.5 样本（44.1kHz、pps=44100/127.5）。首列实际查询
    // [0,128) 消费 128 样本，层级覆盖 128（浮点跨度 127.5 只选到 32）。
    {
        const ContentTimelineProjection projection{0.0, 10.0, 0.0, 10.0};
        const double pixelsPerSecond = 44100.0 / 127.5;
        const auto plan = planWaveformPreheat(projection, *identityGrid, 44100.0,
                                              0.0, pixelsPerSecond, 0, 1000);
        if (!plan.valid || plan.startSample != 0)
            return false;
        if (plan.levelCount < 2)
            return false;
        if (plan.endSampleExclusive != 127500)
            return false;
    }
    return true;
}

bool verifyTimeToolNoteEdgeDrag()
{
    InteractionState state;
    ViewMapper mapper;
    mapper.pixelsPerSecond = 1000.0;
    mapper.pixelsPerSemitone = 10.0f;
    mapper.maxMidi = 72.0f;
    const auto original = TimeGridSnapshot::makeIdentity(1.0);
    auto active = original;
    std::vector<Note> notes(2);
    notes[0].startTime = 0.2;
    notes[0].endTime = 0.25;
    notes[1].startTime = 0.25;
    notes[1].endTime = 0.32;
    for (auto& note : notes) {
        note.pitch = 220.0f;
        note.originalPitch = 220.0f;
    }
    const ContentTimelineProjection projection{0.0, 1.0, 0.0, 1.0};
    int commits = 0;
    bool usesOriginal = false;
    auto cursor = juce::MouseCursor(juce::MouseCursor::NormalCursor);
    PianoRollToolHandler::Context ctx{};
    ctx.getState = [&]() -> InteractionState& { return state; };
    ctx.getViewMapper = [&] { return mapper; };
    ctx.getPianoKeyWidth = [] { return 0; };
    ctx.getContentProjection = [&] { return projection; };
    ctx.getCommittedNotes = [&]() -> const std::vector<Note>& { return notes; };
    ctx.getActiveContentTimeGrid = [&] { return active; };
    ctx.grabKeyboardFocus = [] {};
    ctx.clearNoteDraft = [] {};
    ctx.setMouseCursor = [&](const juce::MouseCursor& next) { cursor = next; };
    ctx.commitTimeGrid = [&](auto next, auto previous, juce::String) {
        ++commits;
        usesOriginal = previous == active;
        active = std::move(next);
        return true;
    };
    PianoRollToolHandler tool(std::move(ctx));
    tool.setTool(ToolId::TimeTool);
    juce::Component target;
    const float y = mapper.freqToY(notes[0].getAdjustedPitch());
    const auto event = [&](float x, bool dragged = false) {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {x, y},
                                juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                &target, &target, now, {250.0f, y}, now, 1, dragged);
    };
    tool.mouseMove(event(250.0f));
    tool.mouseDown(event(250.0f));
    tool.mouseDrag(event(256.0f, true));
    tool.mouseUp(event(256.0f));
    if (cursor != juce::MouseCursor(juce::MouseCursor::LeftRightResizeCursor)
        || commits != 0 || active != original || state.timeTool.dragNoteBoundarySnapshot) {
        std::fputs("Time tool: hover or sub-threshold gesture failed.\n", stderr);
        return false;
    }
    tool.mouseDown(event(250.0f));
    tool.mouseDrag(event(265.0f, true));
    if (commits != 0 || !state.timeTool.isDraggingHandle)
        return false;
    tool.mouseUp(event(265.0f));
    if (commits != 1 || !usesOriginal || active->handles().size() != 5
        || std::abs(active->tauForward(0.25) - 0.265) > 1e-12
        || active->tauForward(0.2) != 0.2 || active->tauForward(0.32) != 0.32) {
        std::fputs("Time tool: edge drag did not commit one local warp with its pins.\n", stderr);
        return false;
    }

    active = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 0.246, 0.246, HandleKind::UserAdded},
        {3, 1.0, 1.0, HandleKind::ClipEnd}
    });
    tool.mouseDown(event(250.0f));
    if (state.timeTool.draggedHandleId != 2 || state.timeTool.dragNoteBoundarySnapshot) {
        std::fputs("Time tool: nearby existing handle did not take priority.\n", stderr);
        return false;
    }
    tool.mouseUp(event(250.0f));
    std::puts("Time tool: note-edge hover, click without pins, single local commit, and existing handle priority.");
    return true;
}

bool verifyEqPopupLayout()
{
    juce::Component parent;
    parent.setSize(1000, 600);
    EqPopupComponent popup;
    parent.addAndMakeVisible(popup);
    EqSettings empty;
    empty.filters.clear();
    popup.setEqSettings(empty);
    popup.setBounds(30, 40, 180, 135);
    // 上游重構移除了 isPreviewMode() 存取器：預覽/編輯模式的可觀測差異是調整角落
    // （resizeCorner）只在編輯模式可見，且預覽模式固定為開啟前的卡片邊界。
    const auto resizeCornerVisible = [&]() {
        for (auto* child : popup.getChildren())
            if (dynamic_cast<juce::ResizableCornerComponent*>(child) != nullptr)
                return child->isVisible();
        return false;
    };
    popup.openEditor({});
    auto* corner = popup.getComponentAt(popup.getWidth() - 4, popup.getHeight() - 4);
    if (!resizeCornerVisible() || popup.getWidth() != 837 || popup.getHeight() != 502
        || !parent.getLocalBounds().contains(popup.getBounds())
        || dynamic_cast<juce::ResizableCornerComponent*>(corner) == nullptr)
    {
        std::fputs("EQ popup: default editor bounds or resize handle are wrong\n", stderr);
        return false;
    }

    const auto event = [](juce::Component& target, juce::Point<float> position,
                          juce::Point<float> start, int clicks, bool dragged) {
        const auto now = juce::Time::getCurrentTime();
        return juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), position,
                                juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                                &target, &target, now, start, now, clicks, dragged);
    };
    const juce::Point<float> start {14.0f, 14.0f};
    juce::Point<int> saved;
    popup.onEditorResized = [&](juce::Point<int> size) { saved = size; };
    corner->mouseDown(event(*corner, start, start, 1, false));
    corner->mouseDrag(event(*corner, start + juce::Point<float>{1000, 1000}, start, 1, true));
    corner->mouseUp(event(*corner, start, start, 1, true));
    if (popup.getRight() != parent.getWidth() || popup.getBottom() != parent.getHeight()
        || saved != juce::Point<int>{popup.getWidth(), popup.getHeight()})
    {
        std::fputs("EQ popup: resize exceeded parent or failed to save the size\n", stderr);
        return false;
    }

    popup.toggleMaximize();
    if (resizeCornerVisible() || popup.getBounds() != juce::Rectangle<int>(30, 40, 180, 135))
        return false;
    popup.toggleMaximize();
    if (!resizeCornerVisible() || popup.getWidth() != saved.x || popup.getHeight() != saved.y)
        return false;

    int filters = 0;
    popup.onCommitSettings = [&](const EqSettings& settings) {
        filters = static_cast<int>(settings.filters.size());
    };
    const juce::Point<float> bandPosition{static_cast<float>(popup.getWidth() - 100), 150.0f};
    popup.mouseDoubleClick(event(popup, bandPosition, bandPosition, 2, false));
    if (filters != 1)
    {
        std::fputs("EQ popup: cannot add a band in the enlarged graph\n", stderr);
        return false;
    }

    EqSettings edgeSettings;
    edgeSettings.filters = {{EqFilterType::HighShelf, 20000.0f, -12.0f}};
    popup.setEqSettings(edgeSettings);
    bool removed = false;
    float gain = -12.0f;
    popup.onRemoveEq = [&] { removed = true; };
    popup.onCommitSettings = [&](const EqSettings& settings) { gain = settings.filters.front().gainDb; };
    const juce::Point<float> edge{static_cast<float>(popup.getWidth() - 3),
                                 static_cast<float>(corner->getY() - 3)};
    const auto moved = edge - juce::Point<float>{0, 30};
    if (popup.getComponentAt(edge.toInt()) != &popup)
    {
        std::fputs("EQ popup: resize handle intercepts the bottom-right band\n", stderr);
        return false;
    }
    popup.mouseDown(event(popup, edge, edge, 1, false));
    popup.mouseDrag(event(popup, moved, edge, 1, true));
    popup.mouseUp(event(popup, moved, edge, 1, true));
    popup.mouseDoubleClick(event(popup, moved, moved, 2, false));
    if (gain <= -12.0f || !removed)
    {
        std::fputs("EQ popup: bottom-right band did not drag or double-click\n", stderr);
        return false;
    }
    std::puts("EQ popup: bottom-right 20 kHz / -12 dB band can be selected, dragged and removed.");

    corner->mouseDown(event(*corner, start, start, 1, false));
    corner->mouseDrag(event(*corner, start - juce::Point<float>{1000, 1000}, start, 1, true));
    corner->mouseUp(event(*corner, start, start, 1, true));
    if (popup.getWidth() != 320 || popup.getHeight() != 240)
        return false;

    parent.setSize(210, 150);
    if (popup.getBounds() != parent.getLocalBounds())
        return false;
    const auto manualSize = saved;
    corner->mouseDown(event(*corner, start, start, 1, false));
    corner->mouseDrag(event(*corner, start + juce::Point<float>{100, 100}, start, 1, true));
    corner->mouseUp(event(*corner, start, start, 1, true));
    if (popup.getBounds() != parent.getLocalBounds() || saved != manualSize)
    {
        std::fputs("EQ popup: blocked resize overwrote the remembered size\n", stderr);
        return false;
    }
    parent.setSize(1000, 600);
    popup.toggleMaximize();
    popup.toggleMaximize();
    if (juce::Point<int>{popup.getWidth(), popup.getHeight()} != manualSize)
    {
        std::fputs("EQ popup: editor did not reopen at the manual size after parent growth\n", stderr);
        return false;
    }
    std::puts("EQ popup: blocked resize after parent shrink preserves the remembered manual size.");
    parent.setSize(0, 0);
    if (!popup.getBounds().isEmpty())
        return false;
    std::puts("EQ popup: larger default, bounded drag and parent shrink, remembered size, and enlarged graph editing.");
    return true;
}

bool verifyPlayheadSeekDisplay()
{
    // 上游重構後 PlayHeadState 不再有 blockDurationSeconds：塊量化抖動過濾改由
    // 投影快照自帶的 blockStartSeconds 判斷「同一塊內的回退」，呈現唯一提交點為
    // stepPlayheadPresentation。以下用 0.03125s（512/16k）塊邊界重寫原有語義：
    // 停播跟隨宿主精確位置；停播中 pending seek 直接畫手勢落點（繞開一切投影抖動）；
    // 起播當幀交還宿主；播放中同塊內微小回退保持畫面、跨塊邊界的真回退立即跟隨。
    OpenTune::PlayHeadState playhead;
    OpenTune::UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);

    // 停播：宿主報什麼畫什麼（無保持、無量化）。
    if (Probe::displayPlayhead(roll, 4.0, 4.0, -1.0, false) != 4.0
        || Probe::displayPlayhead(roll, 3.984375, 3.984375, -1.0, false) != 3.984375)
    {
        std::fputs("Playhead: paused transport did not paint the host position exactly.\n", stderr);
        return false;
    }

    // 停播 pending seek：宿主位置未動時畫手勢落點 3.0（繞開量化），宿主到位後交還。
    Probe::seedPausedPendingSeek(roll, 3.984375, 3.0);
    if (Probe::displayPlayhead(roll, 3.984375, 3.984375, -1.0, false) != 3.0
        || Probe::displayPlayhead(roll, 3.0, 3.0, -1.0, false) != 3.0)
    {
        std::fputs("Playhead: a pending paused seek did not paint the gesture target exactly.\n", stderr);
        return false;
    }

    // 起播當幀：pending 立即失效，交還宿主走帶。
    if (Probe::displayPlayhead(roll, 3.0, 3.0, 3.0, true, true) != 3.0)
    {
        std::fputs("Playhead: starting playback did not hand the seek back to the host.\n", stderr);
        return false;
    }

    // 播放中：投影走到 4.0（前進）直接跟隨，畫面鎖在塊起點 4.0；之後報回 3.984375
    // 已低於畫面鎖塊起點 4.0（宿主投影不會把同一邏輯塊重起），跨塊視為真回退，
    // 跟隨 3.984375 並重鎖塊起點 3.96875。再報回 3.9765625 仍在畫面鎖塊窗口內
    // （候選 ≥ 3.96875）是塊量化餘量，畫面保持 3.984375；跨塊邊界（低於 3.96875）
    // 的 3.0 視為真回退（定位/循環回卷），立即跟隨。
    if (Probe::displayPlayhead(roll, 4.0, 4.0, 4.0, true) != 4.0
        || Probe::displayPlayhead(roll, 3.984375, 3.984375, 3.96875, true) != 3.984375
        || Probe::displayPlayhead(roll, 3.9765625, 3.9765625, 3.96875, true) != 3.984375
        || Probe::displayPlayhead(roll, 3.0, 3.0, 2.96875, true) != 3.0)
    {
        std::fputs("Playhead: in-block jitter was not held or a cross-block backward seek did not follow.\n",
                   stderr);
        return false;
    }
    std::puts("Playhead: paused positions paint exactly, pending seeks paint the gesture target, "
              "in-block jitter is held and cross-block backward seeks follow immediately.");
    return true;
}

// UI-05：能量渐变与轮廓共用唯一 x→source 映射（PianoRollTimeMap::xToSource）。
// 非均匀 TimeGrid 下新映射与旧线性反推不同；均匀网格下二者结果一致。
// UI-05 旧实现（按像素列在音符两端线性反推源时间，再取 F0 帧）原样保留作 oracle。
int legacyLinearEnergyFrameAtX(const PianoRollTimeMap& map, const F0Timeline& timeline, int x,
                               double start, double end, int x1, int x2)
{
    juce::ignoreUnused(map);
    const float srcTime = static_cast<float>(start + (end - start)
        * (static_cast<float>(x - x1) / static_cast<float>(x2 - x1)));
    return timeline.frameAtOrBefore(srcTime);
}

bool verifyEnergyFrameMapping()
{
    const F0Timeline timeline(160, 16000, 800);  // 100 帧/秒，[0,8)s
    const ContentTimelineProjection projection{0.0, 8.0, 0.0, 8.0};
    ViewMapper coords;
    coords.visibleStartSeconds = 0.0;
    coords.pixelsPerSecond = 97.0;
    coords.contentStartX = 0;
    const double start = 1.0;
    const double end = 4.0;

    const auto checkGrid = [&](const TimeGridSnapshot& grid, bool expectSameAsLinear) {
        const PianoRollTimeMap map(projection, grid, coords);
        const int x1 = map.sourceToX(start);
        const int x2 = map.sourceToX(end);
        bool sawLinearDifference = false;
        // 逐列对拍：旧线性参考实现与轮廓同映射两者都逐列检查，不只判“出现过差异”。
        for (int x = x1; x < x2; ++x) {
            const int frame = energyFrameAtX(map, timeline, x);
            const int legacyFrame = legacyLinearEnergyFrameAtX(map, timeline, x, start, end, x1, x2);
            if (frame != legacyFrame)
                sawLinearDifference = true;
            if (expectSameAsLinear && frame != legacyFrame)
                return false;
            // 与音符轮廓同映射：轮廓第 f 帧画在 sourceToXExact(timeAtFrame(f))，
            // 能量渐变在该列取的帧必须是覆盖这一列的轮廓帧跨距。
            if (frame < 0)
                return false;
            const double frameX = map.sourceToXExact(timeline.timeAtFrame(frame));
            const double nextFrameX = map.sourceToXExact(timeline.timeAtFrame(frame + 1));
            if (x < frameX - 1e-6 || x >= nextFrameX + 1e-6)
                return false;
        }
        return expectSameAsLinear ? !sawLinearDifference : sawLinearDifference;
    };

    const auto identity = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 8.0, 8.0, HandleKind::ClipEnd},
    });
    const auto nonUniform = TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, HandleKind::ClipStart},
        {2, 4.0, 2.5, HandleKind::UserAdded},
        {3, 8.0, 8.0, HandleKind::ClipEnd},
    });
    return identity && nonUniform
        && checkGrid(*identity, true)
        && checkGrid(*nonUniform, false);
}

// UI-03：2000 音符 + NoteIndex 快照，唯一命中查询在重叠/零时长/边界时间上
// 与暴力扫描逐值相等（存储索引集合相等）。
std::shared_ptr<EditableContentSnapshot> makeDenseSnapshot()
{
    constexpr int kNoteCount = 2000;
    auto snapshot = std::make_shared<EditableContentSnapshot>();
    snapshot->notes.reserve(kNoteCount);
    for (int i = 0; i < kNoteCount; ++i) {
        Note note;
        note.startTime = 0.01 * static_cast<double>(i);
        note.endTime = note.startTime + ((i % 7 == 0) ? 0.0 : 0.035);  // 含零时长
        note.pitch = note.originalPitch = 220.0f;
        snapshot->notes.push_back(note);
    }
    snapshot->noteIndex = std::make_shared<const NoteIndex>(NoteIndex::build(snapshot->notes));
    // 恒等 TimeGrid（覆盖全部音符），placement 用 0..21s 恒等投影：timeline == source。
    snapshot->timeGrid = TimeGridSnapshot::makeIdentity(21.0);
    snapshot->audioBuffer = std::make_shared<juce::AudioBuffer<float>>(1, 44100);
    snapshot->audioSampleRate = 44100.0;
    snapshot->noteTopologyInitialized = true;
    return snapshot;
}

bool verifyPlayheadHitIndex()
{
    const auto snapshot = makeDenseSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(800, 400);
    const ContentKey key{DomainKind::StandaloneClip, 7};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested) {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);

    const auto item = Probe::buildItem(roll, key);
    if (!item || item->displayNotes == nullptr) {
        std::fprintf(stderr, "dense snapshot render item missing notes\n");
        return false;
    }
    if (!Probe::itemIndex(roll, *item)) {
        std::fprintf(stderr, "dense snapshot render item missing the note index\n");
        return false;
    }
    const auto& notes = *item->displayNotes;
    const auto brute = [&notes](double t) {
        std::vector<int> out;
        for (int i = 0; i < static_cast<int>(notes.size()); ++i) {
            const auto& note = notes[static_cast<std::size_t>(i)];
            if (t >= note.startTime && t < note.endTime)
                out.push_back(i);
        }
        std::sort(out.begin(), out.end());
        return out;
    };

    const std::vector<double> probeTimes{
        -1.0, 0.0, 0.005, 0.01, 0.0125, 0.02, 0.035, 0.0350001, 0.05,
        9.99, 10.0, 10.0005, 10.49, 10.5, 19.99, 20.5,
    };
    for (const double t : probeTimes) {
        const auto hits = Probe::hitStorageIndices(roll, *item, t, true);
        if (hits != brute(t)) {
            std::fprintf(stderr, "index hit mismatch at t=%.6f (hits %zu)\n", t, hits.size());
            return false;
        }
    }
    return true;
}

// UI-06：音符层与波形层各自失效；音符层失效（EQ 提交路径）后 paint 不重栅波形层。
bool verifyLayeredDirty()
{
    const auto snapshot = makeSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 8};
    constexpr ContentTimelineProjection placement{2.0, 48.0, 0.0, 48.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested) {
        return requested == key ? snapshot : nullptr;
    });
    const bool initialProjectionChanged =
        roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement);
    if (!initialProjectionChanged) {
        std::fprintf(stderr, "initial content install must report the projection change\n");
        return false;
    }
    // 无变化调用：返回 false 且不改动已有脏位（真值不变不产生新工作）。
    if (roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement)) {
        std::fprintf(stderr, "no-op content update must return false\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "no-op content update must keep the pending layer dirty flags\n");
        return false;
    }
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);

    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags\n");
        return false;
    }

    // 音符层失效（EQ 提交与其它音符/音高编辑的唯一入口）→ 波形层保持干净。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBefore = Probe::contentRasters(roll);
    Probe::invalidateNotes(roll);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-layer invalidation must not dirty the waveform layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBefore
        || Probe::waveformQueryCount(roll) != 0 || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-layer invalidate rasterized the waveform layer\n");
        return false;
    }

    // 波形层失效不强制音符层重栅。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersAfterNotes = Probe::contentRasters(roll);
    Probe::invalidateWaveform(roll);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-layer invalidation must not dirty the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersAfterNotes
        || Probe::waveformQueryCount(roll) != 1 || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-layer invalidate rasterized the note layer or missed the waveform\n");
        return false;
    }

    // 曲线-only 真实生产入口：同 key/buffer/sampleRate/projection、新曲线快照 → 只脏音符层。
    const auto& oldCurve = *snapshot->pitchCurve;
    const auto nextCurve = std::make_shared<const PitchCurveSnapshot>(
        oldCurve.getOriginalF0Ref(), oldCurve.getOriginalEnergyRef(), oldCurve.getCorrectionSegments(),
        oldCurve.getHopSize(), oldCurve.getSampleRate(), oldCurve.getRenderGeneration() + 1,
        oldCurve.getErasedRanges(), oldCurve.getOriginSeconds());
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeCurve = Probe::contentRasters(roll);
    if (roll.setEditedContentAndProjection(key, nextCurve, snapshot->audioBuffer,
                                           snapshot->audioSampleRate, placement)) {
        std::fprintf(stderr, "curve-only content update must not report a projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "curve-only content update must dirty only the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBeforeCurve
        || Probe::waveformQueryCount(roll) != 0 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "curve-only content update rasterized the waveform layer or skipped notes\n");
        return false;
    }

    // 投影-only：两层 X 映射都变，两层都置脏并重绘，返回值 true。
    const ContentTimelineProjection shiftedPlacement{2.5, 48.0, 0.0, 48.0};
    if (!roll.setEditedContentAndProjection(key, nextCurve, snapshot->audioBuffer,
                                            snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "projection-only update must report the projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "projection-only update must dirty both layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint after projection-only update must clear both layer dirty flags\n");
        return false;
    }

    // 仅 buffer 变化：返回 false，只脏波形层，音符层不重栅。
    const auto nextBuffer = std::make_shared<const juce::AudioBuffer<float>>(*snapshot->audioBuffer);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeBuffer = Probe::contentRasters(roll);
    if (roll.setEditedContentAndProjection(key, nextCurve, nextBuffer,
                                           snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "buffer-only update must not report a projection change\n");
        return false;
    }
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "buffer-only update must dirty only the waveform layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersBeforeBuffer
        || Probe::waveformQueryCount(roll) != 1 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "buffer-only update rasterized the note layer or missed the waveform\n");
        return false;
    }

    // 内容切换（同投影、同曲线、同 buffer）：返回 false，两层都脏，paint 后齐清。
    const ContentKey otherKey{DomainKind::StandaloneClip, 9};
    roll.setReadContentSnapshot([key, otherKey, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return (requested == key || requested == otherKey) ? snapshot : nullptr;
    });
    if (roll.setEditedContentAndProjection(otherKey, nextCurve, nextBuffer,
                                           snapshot->audioSampleRate, shiftedPlacement)) {
        std::fprintf(stderr, "content switch with same projection must not report a projection change\n");
        return false;
    }
    if (!Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "content switch must dirty both layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint after content switch must clear both layer dirty flags\n");
        return false;
    }
    return true;
}

// UI-06：真实 EQ 提交入口（applyEqSettingsToSelection → processor 提交 → installCommittedNotes
// → requestNotesRedraw 唯一音符层入口）只置音符层脏位，paint 不重栅波形层。
bool verifyEqCommitLayer()
{
    OpenTuneAudioProcessor processor;
    processor.prepareToPlay(44100.0, 512);
    auto* repository = processor.getStandaloneContentRepository();
    if (repository == nullptr) {
        std::fprintf(stderr, "processor has no standalone content repository\n");
        return false;
    }
    const auto key = repository->createClip();
    auto* content = repository->findClip(key);
    if (!key.isValid() || content == nullptr) {
        std::fprintf(stderr, "failed to create clip content fixture\n");
        return false;
    }
    constexpr double sampleRate = 1000.0;
    constexpr int hopSize = 256;
    constexpr int frameCount = 100;
    ContentState state;
    state.sampleRate = sampleRate;
    auto audio = std::make_shared<juce::AudioBuffer<float>>(1, frameCount * hopSize);
    audio->clear();
    state.audioBuffer = std::move(audio);
    auto curve = std::make_shared<PitchCurve>();
    curve->setSampleRate(sampleRate);
    curve->setHopSize(hopSize);
    curve->setOriginalF0(std::vector<float>(frameCount, 220.0f));
    state.analysis.originalF0State = OriginalF0State::Ready;
    state.analysis.pitchCurve = std::move(curve);
    Note note;
    note.startTime = 0.0;
    note.endTime = 1.0;
    note.pitch = 220.0f;
    note.originalPitch = 220.0f;
    state.notes = {note};
    state.noteTopologyInitialized = true;
    state.notesRevision = 1;
    content->initializeContent(std::move(state));

    const auto snapshot = processor.getContentSnapshot(key);
    if (snapshot == nullptr || snapshot->noteIndex == nullptr) {
        std::fprintf(stderr, "published snapshot must carry the note index\n");
        return false;
    }

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    roll.setProcessor(&processor);
    roll.setReadContentSnapshot([&processor, key](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? processor.getContentSnapshot(key) : nullptr;
    });
    constexpr ContentTimelineProjection placement{0.0, 48.0, 0.0, 48.0};
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags before EQ\n");
        return false;
    }

    Probe::primeEqTargets(roll, {0}, snapshot->notesRevision);
    EqSettings settings;
    settings.filters[1].gainDb = 6.0f;

    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBefore = Probe::contentRasters(roll);
    Probe::applyEqSettings(roll, settings);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "real EQ commit must dirty only the note layer\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBefore
        || Probe::waveformQueryCount(roll) != 0 || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "real EQ commit rasterized the waveform layer or skipped notes\n");
        return false;
    }
    return true;
}

// UI-06：commitCameraDelta 分层判定——只有音符层脏/只有波形层脏/静态层同帧，
// 平移与同相机路径都不得把两层互相牵连成全量重栅。
bool verifyCameraDeltaLayering()
{
    const auto snapshot = makeDenseSnapshot();
    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(1000, 600);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 8};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto& cache = roll.getWaveformMipmapCache();
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "full paint must clear both layer dirty flags before pan tests\n");
        return false;
    }

    // (a) 静态层 + 波形层同帧脏、无相机变化：音符层不脏、不重栅。
    const int contentRastersBeforeStatic = Probe::contentRasters(roll);
    roll.setShowWaveform(false);
    roll.setBackgroundBrightness(0.9f);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform/static setters must dirty only their own layers\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) != contentRastersBeforeStatic
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "static+waveform dirty with an unchanged camera must not rasterize notes\n");
        return false;
    }
    roll.setShowWaveform(true);
    while (!cache.isComplete())
        cache.buildIncremental(100.0);
    Probe::capture(roll, 1.0f);

    // (b) 全部干净的小步水平平移：音符层与波形层都不置全量脏位，只排入条带栅格。
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforePan = Probe::contentRasters(roll);
    const int staticRastersBeforePan = Probe::staticRasters(roll);
    const double startBeforePan = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -40.0);
    if (Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "clean horizontal pan must not mark either layer fully dirty\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    const auto pannedView = Probe::surfaceView(roll);
    if (pannedView.camera.visibleStartSeconds == startBeforePan
        || pannedView.camera.visibleStartSeconds != roll.viewportState().camera.visibleStartSeconds
        || Probe::contentRasters(roll) <= contentRastersBeforePan
        || Probe::staticRasters(roll) <= staticRastersBeforePan
        || Probe::waveformQueryCount(roll) != 0
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr,
                     "clean horizontal pan mismatch: start %.6f -> %.6f (view %.6f), contentRasters %d->%d, "
                     "staticRasters %d->%d, wfQuery %d, dirty %d/%d\n",
                     startBeforePan, pannedView.camera.visibleStartSeconds,
                     roll.viewportState().camera.visibleStartSeconds,
                     contentRastersBeforePan, Probe::contentRasters(roll),
                     staticRastersBeforePan, Probe::staticRasters(roll), Probe::waveformQueryCount(roll),
                     Probe::notesDirty(roll) ? 1 : 0, Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }

    // (c) 只有波形层脏 + 平移：音符层仍走条带（不置全量脏位），波形走全量查询。
    Probe::invalidateWaveform(roll);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeWavePan = Probe::contentRasters(roll);
    const double startBeforeWavePan = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -40.0);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform-only dirty pan must keep the note layer out of full raster\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    const auto wavePannedView = Probe::surfaceView(roll);
    if (wavePannedView.camera.visibleStartSeconds == startBeforeWavePan
        || wavePannedView.camera.visibleStartSeconds != roll.viewportState().camera.visibleStartSeconds
        || Probe::contentRasters(roll) <= contentRastersBeforeWavePan
        || Probe::waveformQueryCount(roll) != 1
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr,
                     "waveform-only dirty pan mismatch: start %.6f -> %.6f (view %.6f), contentRasters %d->%d, "
                     "wfQuery %d, dirty %d/%d\n",
                     startBeforeWavePan, wavePannedView.camera.visibleStartSeconds,
                     roll.viewportState().camera.visibleStartSeconds,
                     contentRastersBeforeWavePan, Probe::contentRasters(roll), Probe::waveformQueryCount(roll),
                     Probe::notesDirty(roll) ? 1 : 0, Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }

    // (d) 只有音符层脏 + 平移：音符层全量重建，波形层仍走条带（不触发全量查询）。
    Probe::invalidateNotes(roll);
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeNotePan = Probe::contentRasters(roll);
    Probe::scrollHorizontally(roll, -40.0);
    if (!Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-only dirty pan must keep the waveform out of full raster\n");
        return false;
    }
    Probe::capture(roll, 1.0f);
    if (Probe::contentRasters(roll) <= contentRastersBeforeNotePan
        || Probe::waveformQueryCount(roll) != 0
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "note-only dirty pan must keep the waveform on the strip path\n");
        return false;
    }

    // (e) 仅波形层脏 + 静态层同帧脏 + 亚像素相机变化：不得全量提交重栅音符层，
    // 亚像素残差保留在相机与表面之间等待累积。
    Probe::invalidateWaveform(roll);
    roll.setBackgroundBrightness(0.8f);
    if (Probe::notesDirty(roll) || !Probe::waveformDirty(roll)) {
        std::fprintf(stderr, "waveform/static setters must dirty only their own layers before subpixel pan\n");
        return false;
    }
    Probe::resetWaveformQueryProbe(roll);
    const int contentRastersBeforeSubpixel = Probe::contentRasters(roll);
    const double startBeforeSubpixel = roll.viewportState().camera.visibleStartSeconds;
    Probe::scrollHorizontally(roll, -0.25);
    Probe::capture(roll, 1.0f);
    const auto subpixelView = Probe::surfaceView(roll);
    if (Probe::contentRasters(roll) != contentRastersBeforeSubpixel
        || Probe::waveformQueryCount(roll) != 1
        || Probe::notesDirty(roll) || Probe::waveformDirty(roll)
        || subpixelView.camera.visibleStartSeconds != startBeforeSubpixel
        || roll.viewportState().camera.visibleStartSeconds == startBeforeSubpixel) {
        std::fprintf(stderr,
                     "waveform/static dirty + subpixel camera change must not rebuild the note layer "
                     "(contentRasters %d->%d, wfQuery %d, dirty %d/%d)\n",
                     contentRastersBeforeSubpixel, Probe::contentRasters(roll),
                     Probe::waveformQueryCount(roll), Probe::notesDirty(roll) ? 1 : 0,
                     Probe::waveformDirty(roll) ? 1 : 0);
        return false;
    }
    return true;
}

bool verifyPlayheadHitCacheAndOwnership()
{
    const auto bruteHits = [](const std::vector<Note>& notes, double t) {
        std::vector<int> out;
        for (int i = 0; i < static_cast<int>(notes.size()); ++i) {
            const auto& note = notes[static_cast<std::size_t>(i)];
            if (t >= note.startTime && t < note.endTime)
                out.push_back(i);
        }
        std::sort(out.begin(), out.end());
        return out;
    };

    // 无索引快照：查询路径不得按需建索引（item 的索引就是快照索引，空即空）。
    {
        const auto noIndexSnapshot = makeSnapshot();
        PlayHeadState playhead;
        UndoManager undo;
        PianoRollComponent roll(playhead, undo, {}, false);
        roll.setSize(800, 400);
        const ContentKey key{DomainKind::StandaloneClip, 6};
        roll.setReadContentSnapshot([key, noIndexSnapshot](ContentKey requested)
                                        -> std::shared_ptr<const EditableContentSnapshot> {
            return requested == key ? noIndexSnapshot : nullptr;
        });
        constexpr ContentTimelineProjection placement{0.0, 48.0, 0.0, 48.0};
        roll.setEditedContentAndProjection(key, noIndexSnapshot->pitchCurve, noIndexSnapshot->audioBuffer,
                                           noIndexSnapshot->audioSampleRate, placement);
        const auto item = Probe::buildItem(roll, key);
        if (!item || Probe::itemIndex(roll, *item) != nullptr) {
            std::fprintf(stderr, "snapshot without a note index must not get an on-demand index\n");
            return false;
        }
    }

    auto snapshot = makeDenseSnapshot();
    // 高音区（约 midi 95，2000 Hz）落在默认镜头（pps*25、maxMidi 108）可视音高范围内，
    // 高亮绘制可在帧上观测。
    for (auto& note : snapshot->notes)
        note.pitch = note.originalPitch = 2000.0f;
    const std::vector<Note> committedNotes = snapshot->notes;
    const auto expectedAtPlayhead = bruteHits(committedNotes, 0.05);
    if (expectedAtPlayhead.empty()) {
        std::fprintf(stderr, "dense fixture has no note at 0.05s\n");
        return false;
    }

    PlayHeadState playhead;
    UndoManager undo;
    PianoRollComponent roll(playhead, undo, {}, false);
    roll.setSize(800, 400);
    roll.setShowWaveform(true);
    roll.setShowPianoKeyboard(true);
    const ContentKey key{DomainKind::StandaloneClip, 7};
    constexpr ContentTimelineProjection placement{0.0, 21.0, 0.0, 21.0};
    roll.setReadContentSnapshot([key, snapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot->pitchCurve, snapshot->audioBuffer,
                                       snapshot->audioSampleRate, placement);
    auto item = Probe::buildItem(roll, key);
    if (!item || item->displayNotes == nullptr || !Probe::itemIndex(roll, *item)) {
        std::fprintf(stderr, "dense render item missing notes/index\n");
        return false;
    }

    // paint 只读缓存：缓存为空时既不查询也不绘制命中高亮。
    Probe::setPlayheadForPaint(roll, 0.05, true);
    Probe::resetHitQueryCount(roll);
    const auto frameWithoutHits = Probe::capture(roll, 1.0f);
    if (Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "paint must not query playhead hit notes\n");
        return false;
    }
    if (!Probe::hitCacheEmpty(roll)) {
        std::fprintf(stderr, "paint must not populate the hit cache\n");
        return false;
    }

    // VBlank 等价写点：唯一查询一次，写入缓存。
    Probe::resetHitQueryCount(roll);
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::hitQueryCount(roll) != 1) {
        std::fprintf(stderr, "cache refresh must use exactly one hit query\n");
        return false;
    }
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expectedAtPlayhead) {
        std::fprintf(stderr, "cached hit set differs from the brute-force oracle\n");
        return false;
    }

    // paint 读缓存绘制高亮，但仍不查询。
    Probe::resetHitQueryCount(roll);
    const auto frameWithHits = Probe::capture(roll, 1.0f);
    if (Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "paint with a populated cache must not query\n");
        return false;
    }
    if (samePixels(frameWithoutHits, frameWithHits)) {
        std::fprintf(stderr, "cached playhead hits must draw the highlight overlay\n");
        return false;
    }

    // 所有权：快照/索引的外部引用释放后，缓存仍持有对象且可读；内容切换清缓存并释放。
    item.reset();
    const EditableContentSnapshot* rawSnapshot = snapshot.get();
    std::weak_ptr<const EditableContentSnapshot> weakSnapshot = snapshot;
    std::weak_ptr<const NoteIndex> weakSnapshotIndex = snapshot->noteIndex;
    roll.setReadContentSnapshot([](ContentKey) -> std::shared_ptr<const EditableContentSnapshot> {
        return nullptr;
    });
    snapshot.reset();
    if (weakSnapshot.expired() || weakSnapshotIndex.expired()) {
        std::fprintf(stderr, "hit cache must own the committed snapshot and note index\n");
        return false;
    }
    PianoRollRenderer::ContentRenderItem rawItem;
    rawItem.committedSnapshot = std::shared_ptr<const EditableContentSnapshot>(
        rawSnapshot, [](const EditableContentSnapshot*) {});
    rawItem.displayNotes = &rawSnapshot->notes;
    if (Probe::cachedHitIndices(roll, rawItem, 0.05, true) != expectedAtPlayhead) {
        std::fprintf(stderr, "cached hits unreadable after external snapshot release\n");
        return false;
    }
    roll.setEditedContentAndProjection(ContentKey{}, nullptr, nullptr, 0.0, {});
    if (!Probe::hitCacheEmpty(roll) || !weakSnapshot.expired() || !weakSnapshotIndex.expired()) {
        std::fprintf(stderr, "content switch must clear the hit cache and release its owners\n");
        return false;
    }

    // 键含 notesRevision 与 contentRevision：任一变化都使缓存失配，且失配时不查询。
    auto snapshot2 = makeDenseSnapshot();
    const auto expected2 = bruteHits(snapshot2->notes, 0.05);
    roll.setReadContentSnapshot([key, snapshot2](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? snapshot2 : nullptr;
    });
    roll.setEditedContentAndProjection(key, snapshot2->pitchCurve, snapshot2->audioBuffer,
                                       snapshot2->audioSampleRate, placement);
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expected2) {
        std::fprintf(stderr, "fresh cache must match the brute-force oracle\n");
        return false;
    }
    const uint64_t notesRevision = snapshot2->notesRevision;
    const uint64_t contentRevision = snapshot2->contentRevision;
    snapshot2->notesRevision = notesRevision + 1;
    Probe::resetHitQueryCount(roll);
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty() || Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "notesRevision change must invalidate cached hits without querying\n");
        return false;
    }
    snapshot2->notesRevision = notesRevision;
    snapshot2->contentRevision = contentRevision + 1;
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty()) {
        std::fprintf(stderr, "contentRevision change must invalidate cached hits\n");
        return false;
    }
    snapshot2->contentRevision = contentRevision;
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expected2) {
        std::fprintf(stderr, "restored revisions must match the cached hits again\n");
        return false;
    }

    // 草稿路径：键用草稿 notesRevision，缓存独立持有草稿索引；begin/clear 清缓存。
    auto draftSnapshot = makeDenseSnapshot();
    // 高音区让命中高亮落在默认镜头内，旧损伤 bounds 可观测。
    for (auto& note : draftSnapshot->notes)
        note.pitch = note.originalPitch = 2000.0f;
    const auto expectedDraft = bruteHits(draftSnapshot->notes, 0.05);
    roll.setReadContentSnapshot([key, draftSnapshot](ContentKey requested)
                                    -> std::shared_ptr<const EditableContentSnapshot> {
        return requested == key ? draftSnapshot : nullptr;
    });
    roll.setEditedContentAndProjection(key, draftSnapshot->pitchCurve, draftSnapshot->audioBuffer,
                                       draftSnapshot->audioSampleRate, placement);
    Probe::beginNoteDraft(roll);
    if (!Probe::draftActive(roll) || !Probe::hitCacheEmpty(roll)) {
        std::fprintf(stderr, "draft begin must invalidate the hit cache\n");
        return false;
    }
    Probe::refreshHitCache(roll, 0.05, true);
    if (Probe::cachedHitStorageIndices(roll, 0.05, true) != expectedDraft) {
        std::fprintf(stderr, "draft hit cache must match the brute-force oracle\n");
        return false;
    }
    // 草稿音符原地改写后：旧高亮损伤必须仍消费写入时固化的旧版本几何 bounds。
    const auto oldHitBounds = Probe::cachedHitBounds(roll);
    const auto oldCachedHits = Probe::cachedHits(roll);
    if (oldHitBounds.size() != oldCachedHits.size() || oldHitBounds.empty()) {
        std::fprintf(stderr, "draft hit cache must freeze highlight bounds when written\n");
        return false;
    }
    bool sawNonEmptyOldBound = false;
    for (const auto& bounds : oldHitBounds)
        sawNonEmptyOldBound = sawNonEmptyOldBound || !bounds.isEmpty();
    if (!sawNonEmptyOldBound) {
        std::fprintf(stderr, "draft hit bounds fixture must be visible at the default camera\n");
        return false;
    }
    if (!Probe::mutateDraftHitNoteInPlaceAndBumpRevision(roll, 0.05)) {
        std::fprintf(stderr, "draft hit fixture must contain a note at 0.05s to rewrite\n");
        return false;
    }
    if (Probe::cachedHitBounds(roll) != oldHitBounds) {
        std::fprintf(stderr, "cached hit bounds must keep write-time geometry after in-place draft rewrite\n");
        return false;
    }
    bool sawGeometryChangeFromRewrite = false;
    const auto& rewrittenDraftNotes = Probe::draftWorkingNotes(roll);
    const auto camera = roll.viewportState().camera;
    for (std::size_t i = 0; i < oldCachedHits.size(); ++i) {
        const auto recomputed = Probe::highlightBounds(roll, rewrittenDraftNotes, oldCachedHits[i], camera);
        if (recomputed != oldHitBounds[i])
            sawGeometryChangeFromRewrite = true;
    }
    if (!sawGeometryChangeFromRewrite) {
        std::fprintf(stderr, "in-place draft rewrite must move a previously hit note's geometry\n");
        return false;
    }
    Probe::resetHitQueryCount(roll);
    if (!Probe::cachedHitStorageIndices(roll, 0.05, true).empty() || Probe::hitQueryCount(roll) != 0) {
        std::fprintf(stderr, "draft notesRevision change must invalidate cached hits without querying\n");
        return false;
    }
    Probe::replaceDraftIndex(roll);
    const auto weakDraftIndex = Probe::draftIndex(roll);
    Probe::refreshHitCache(roll, 0.05, true);
    Probe::restoreDraftSnapshotIndex(roll);
    if (weakDraftIndex.expired()) {
        std::fprintf(stderr, "hit cache must own the draft note index\n");
        return false;
    }
    Probe::clearNoteDraft(roll);
    if (!Probe::hitCacheEmpty(roll) || !weakDraftIndex.expired()) {
        std::fprintf(stderr, "draft clear must clear the hit cache and release the draft index\n");
        return false;
    }
    return true;
}

} // namespace

namespace {

bool verifyMixedPitchControlReset()
{
    using namespace OpenTune;
    using a11y::AccessibleKnob;
    using ParameterId = AudioEditingScheme::ParameterId;
    struct Listener final : ParameterPanel::Listener {
        EditableContentSnapshot snapshot;
        int changes = 0;
        // 上游重構後 Listener 統一以 parameterChanged(id, value) 回報（FlexTune/Humanize
        // 等個別回調已被移除）；vibrato 預設值參數也從 planSelectedNoteParameterEdit 拿掉。
        void parameterChanged(ParameterId id, float value) override
        {
            const TestSupport::ContentEditCommandsStub commands;
            const auto patch = planSelectedNoteParameterEdit(
                commands, {DomainKind::StandaloneClip, 1}, snapshot, {0, 1}, snapshot.notesRevision,
                id, value, 0.15f);
            if (patch && patch->changed) {
                snapshot.notes = patch->afterNotes;
                ++changes;
            }
        }
        void noteSplitChanged(float) override {}
        void toolSelected(int) override {}
    } listener;
    listener.snapshot.notes.resize(2);
    auto& notes = listener.snapshot.notes;
    notes[0].endTime = notes[1].startTime = 0.4;
    notes[1].endTime = 0.8;
    notes[1].flexTuneCents = 75.0f;
    notes[1].humanize = 0.5f;
    PitchCurve curve;
    curve.replaceOriginalAnalysis(std::vector<float>(100, 220.0f), {}, 1, 100.0);
    listener.snapshot.pitchCurve = curve.getSnapshot();

    ParameterPanel panel;
    panel.addListener(&listener);
    panel.setNotePitchControls(true, notes[0].flexTuneCents, notes[0].humanize);
    const auto findKnob = [](const auto& self, juce::Component& parent, const juce::String& title) -> AccessibleKnob* {
        if (parent.getTitle() == title)
            if (auto* knob = dynamic_cast<AccessibleKnob*>(&parent))
                return knob;
        for (auto* child : parent.getChildren())
            if (auto* knob = self(self, *child, title))
                return knob;
        return nullptr;
    };
    auto* flex = findKnob(findKnob, panel, "Flex-Tune");
    auto* humanize = findKnob(findKnob, panel, "Humanize");
    if (flex == nullptr || humanize == nullptr || flex->getValue() != 0.0 || humanize->getValue() != 0.0)
        return false;
    const juce::KeyPress reset(juce::KeyPress::backspaceKey);
    flex->keyPressed(reset);
    humanize->keyPressed(reset);
    flex->keyPressed(reset);
    humanize->keyPressed(reset);
    // 上游 2c853ac3 重構（visual notes 與 F0 target 解耦）後，參數值不變的提交也會重建
    // 該音符的修音曲線（字段可能已被部分擦除），故 unchanged reset 不再是 no-op：
    // 四次 Backspace（每個旋鈕兩次）都產生有效 commit，changes 從 2 變為 4。
    if (notes[1].flexTuneCents != 0.0f || notes[1].humanize != 0.0f || listener.changes != 4) {
        std::fprintf(stderr, "Mixed reset left note 2 at %.0f cents / %.2f Humanize (%d edits)\n",
                     notes[1].flexTuneCents, notes[1].humanize, listener.changes);
        return false;
    }
    notes[1].flexTuneCents = 75.0f;
    const auto now = juce::Time::getCurrentTime();
    flex->mouseDoubleClick(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), {},
        juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0, flex, flex, now, {}, now, 2, false));
    if (notes[1].flexTuneCents != 0.0f || listener.changes != 5) {
        std::fputs("Mixed reset ignored a double-click on an already-zero knob\n", stderr);
        return false;
    }
    std::puts("Mixed-selection Backspace and double-click clear pitch controls even when the displayed value is zero.");
    return true;
}

// ── Phase 2 折疊工具帶：OpenTune/OpenDyne 兩種佈局、組按鈕對映、toggle 與記憶子工具同步 ──
struct ToolStripTestListener final : ParameterPanel::Listener {
    void parameterChanged(AudioEditingScheme::ParameterId, float) override {}
    void noteSplitChanged(float) override {}
    void toolSelected(int toolId) override { lastToolId = toolId; }
    int lastToolId = -1;
};

bool verifyParameterPanelToolStrip()
{
    const auto fail = [](const char* message) {
        std::fprintf(stderr, "ParameterPanel tool strip: %s\n", message);
        return false;
    };
    ToolStripTestListener listener;
    ParameterPanel panel;
    panel.addListener(&listener);
    auto& strip = panel.getToolStrip();
    strip.setSize(300, 32);
    // 生產中 strip 由 TopBarComponent 載養（PluginEditor 建構時傳入）；
    // 測試沒有 TopBar，掛進 panel 讓組按鈕的 isShowing() 隨桌面視窗為真，flyout 才能展開。
    panel.addAndMakeVisible(strip);

    const auto findButton = [&](const juce::String& name) -> juce::Button* {
        for (auto* child : strip.getChildren())
            if (auto* button = dynamic_cast<juce::Button*>(child); button != nullptr && button->getName() == name)
                return button;
        return nullptr;
    };
    // 可見按鈕依 x 遞增排列，供佈局順序比對。
    const auto visibleOrder = [&]() -> std::vector<juce::String> {
        std::vector<juce::Button*> buttons;
        for (auto* child : strip.getChildren())
            if (auto* button = dynamic_cast<juce::Button*>(child); button != nullptr && button->isVisible())
                buttons.push_back(button);
        std::sort(buttons.begin(), buttons.end(), [](const auto* a, const auto* b) {
            return a->getX() < b->getX();
        });
        std::vector<juce::String> names;
        for (auto* button : buttons)
            names.push_back(button->getName());
        return names;
    };
    const auto clickButton = [](juce::Button& button, juce::Point<int> local) {
        const auto now = juce::Time::getCurrentTime();
        juce::MouseEvent ev(juce::Desktop::getInstance().getMainMouseSource(), local.toFloat(),
                            juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0,
                            &button, &button, now, local.toFloat(), now, 1, false);
        // juce::Button 的 mouseDown/mouseUp 是 protected；經 Component 介面派送。
        juce::Component& asComponent = button;
        asComponent.mouseDown(ev);
        asComponent.mouseUp(ev);
    };
    // flyout 非 modal、互動全程同步，不再需要泵派送等待 modal 出現。
    const auto expectOrder = [&](const std::vector<juce::String>& expected) {
        return visibleOrder() == expected;
    };

    // ── 1. 預設 OpenTune（experimental off）：Select, DrawGroup, AUTO, EQ；
    //      Time/Scissors/PitchGroup/VolumeEnvelope/pitchGrid 隱藏。 ──
    auto* select = findButton("Select");
    auto* autoTune = findButton("Auto");
    auto* draw = findButton("DrawGroup");
    auto* pitch = findButton("PitchGroup");
    auto* time = findButton("TimeTool");
    auto* scissors = findButton("Scissors");
    auto* envelope = findButton("VolumeEnvelope");
    auto* eq = findButton("EQ");
    if (select == nullptr || autoTune == nullptr || draw == nullptr || pitch == nullptr
        || time == nullptr || scissors == nullptr || envelope == nullptr || eq == nullptr)
        return fail("the strip is missing one of the expected buttons");
    if (!expectOrder({"Select", "DrawGroup", "Auto", "EQ"}))
        return fail("default OpenTune strip order is not Select, DrawGroup, AUTO, EQ");
    if (panel.getPitchGridControl().isVisible())
        return fail("the pitch grid selector must be hidden in OpenTune mode");
    if (!select->getToggleState() || draw->getToggleState())
        return fail("the initial strip must show Select as the active tool");

    // ── 2. experimental 開啟：TimeTool 插入 DrawGroup 與 AUTO 之間。 ──
    panel.setExperimentalFeaturesEnabled(true);
    if (!time->isVisible() || !expectOrder({"Select", "DrawGroup", "TimeTool", "Auto", "EQ"}))
        return fail("experimental features must insert TimeTool between DrawGroup and AUTO");
    panel.setExperimentalFeaturesEnabled(false);
    if (time->isVisible())
        return fail("disabling experimental features did not hide TimeTool");
    panel.setExperimentalFeaturesEnabled(true);

    // ── 3. OpenDyne（mix on）：Select, Scissors, PitchGroup, DrawGroup,
    //      VolumeEnvelope, TimeTool, SNAP, EQ + pitchGrid 可見。 ──
    panel.setOpenDyneMode(true, true);
    if (!expectOrder({"Select", "Scissors", "PitchGroup", "DrawGroup", "VolumeEnvelope", "TimeTool", "Auto", "EQ"}))
        return fail("OpenDyne strip order mismatches the folded layout");
    if (!panel.getPitchGridControl().isVisible())
        return fail("the pitch grid selector must be visible in OpenDyne mode");
    // AUTO/SNAP 切換：OpenDyne 下渲染結果必須與 OpenTune 不同（字串不同即像素不同）。
    const auto renderButton = [](juce::Button& button) {
        juce::Image image(juce::Image::ARGB, button.getWidth(), button.getHeight(), true);
        juce::Graphics g(image);
        button.paintEntireComponent(g, false);
        return image;
    };
    strip.setBounds(0, 0, 300, 32); // 確保按鈕取得佈局尺寸
    const auto dyneAuto = renderButton(*autoTune);

    // ── 4. getToolComponent()：所有 Pitch/Draw 子工具對映到可見的組按鈕。 ──
    for (const auto tool : {ToolId::DrawNote, ToolId::LineAnchor, ToolId::HandDraw, ToolId::Eraser})
        if (panel.getToolComponent(tool) != draw || !panel.getToolComponent(tool)->isVisible())
            return fail("a draw sub-tool does not map to the visible DrawGroup button");
    for (const auto tool : {ToolId::Pitch, ToolId::PitchModulation, ToolId::PitchDrift, ToolId::PitchTransition})
        if (panel.getToolComponent(tool) != pitch || !panel.getToolComponent(tool)->isVisible())
            return fail("a pitch sub-tool does not map to the visible PitchGroup button");
    if (panel.getToolComponent(ToolId::Select) != select
        || panel.getToolComponent(ToolId::Scissors) != scissors
        || panel.getToolComponent(ToolId::VolumeEnvelope) != envelope
        || panel.getToolComponent(ToolId::TimeTool) != time
        || panel.getToolComponent(ToolId::Eq) != eq
        || panel.getToolComponent(ToolId::AutoTune) != autoTune)
        return fail("a standalone tool does not map to its own button");

    // ── 5. setActiveTool()：組成員啟動時組按鈕 toggle 並顯示該子工具圖示/tooltip。 ──
    panel.setActiveTool(static_cast<int>(ToolId::PitchDrift));
    if (!pitch->getToggleState() || draw->getToggleState() || select->getToggleState())
        return fail("activating PitchDrift did not toggle only the pitch group");
    if (!pitch->getTooltip().contains(LOC(kToolODPitchDrift)))
        return fail("the pitch group does not display the remembered PitchDrift sub-tool");
    panel.setActiveTool(static_cast<int>(ToolId::Eraser));
    if (!draw->getToggleState() || pitch->getToggleState())
        return fail("activating Eraser did not toggle only the draw group");
    if (!draw->getTooltip().contains(LOC(kEraser)))
        return fail("the draw group does not display the remembered Eraser sub-tool");
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    if (!select->getToggleState() || draw->getToggleState() || pitch->getToggleState())
        return fail("activating Select did not clear the group toggles");
    // 點擊非活動 DrawGroup 主區（避開右下角箭頭區）：1-click 快切到記憶的 Eraser。
    clickButton(*draw, {3, 3});
    if (listener.lastToolId != static_cast<int>(ToolId::Eraser))
        return fail("clicking an inactive draw group did not quick-switch to the remembered Eraser");
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    listener.lastToolId = -1;

    // flyout 需要 isShowing() 為真才能展開：把 panel 掛上桌面視窗（測試用極小尺寸）。
    // 這也決定 flyout 的 top-level 宿主（flyout 以 addChildComponent 掛在 panel 上）。
    panel.setSize(320, 60);
    panel.setVisible(true);   // Component 預設不可見：不設 true，addToDesktop 後 isShowing() 仍為假
    panel.addToDesktop(0);
    // 掃描 panel 直接子件找出展開中的子工具 flyout：無名 Component 且內含 ToolIconButton 子按鈕。
    const auto findFlyout = [&]() -> juce::Component* {
        for (auto* child : panel.getChildren())
            if (child != &strip && child->getNumChildComponents() > 0
                && dynamic_cast<juce::Button*>(child->getChildComponent(0)) != nullptr)
                return child;
        return nullptr;
    };
    const auto flyoutItem = [&](juce::Component& flyout, const juce::String& name) -> juce::Button* {
        for (auto* child : flyout.getChildren())
            if (auto* button = dynamic_cast<juce::Button*>(child); button != nullptr
                && button->getName() == name)
                return button;
        return nullptr;
    };

    // ── 6. 角落箭頭區點擊：不改工具、無 modal，改開非 modal 的 icon flyout（4 個子工具並排、
    //      記憶的 Eraser 高亮）；點 flyout 內 HandDraw 圖示直接切換並同步記憶 / toggle / tooltip。 ──
    clickButton(*draw, {draw->getWidth() - 2, draw->getHeight() - 2});
    if (listener.lastToolId != -1)
        return fail("clicking the group arrow zone changed the active tool");
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the group flyout must never be a modal menu");
    auto* flyout = findFlyout();
    if (flyout == nullptr || !flyout->isVisible())
        return fail("clicking the corner arrow zone did not open the icon flyout");
    // mix on 的 Draw 組成員：DrawNote / LineAnchor / HandDraw / Eraser 四項 34px 圖示並排。
    if (flyout->getNumChildComponents() != 4)
        return fail("the draw flyout does not list all four sub-tools");
    auto* eraserItem = flyoutItem(*flyout, LOC(kEraser));
    if (eraserItem == nullptr || !eraserItem->getToggleState())
        return fail("the flyout does not highlight the remembered Eraser sub-tool");
    auto* handDrawItem = flyoutItem(*flyout, juce::String(LOC(kTooltipHandDraw)));
    if (handDrawItem == nullptr)
        return fail("Hand Draw is missing from the icon flyout");
    clickButton(*handDrawItem, handDrawItem->getLocalBounds().getCentre());
    if (listener.lastToolId != static_cast<int>(ToolId::HandDraw))
        return fail("clicking a flyout sub-tool icon did not select HandDraw");
    if (!draw->getTooltip().contains(LOC(kTooltipHandDraw)) || !draw->getToggleState())
        return fail("selecting a flyout sub-tool did not update the remembered icon, tooltip and toggle");
    if (flyout->isVisible())
        return fail("the flyout stayed open after a sub-tool was chosen");
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    listener.lastToolId = -1;

    // ── 7. 已活動組點擊：開 flyout 而非重選（listener 不觸發、無 modal）；
    //      右鍵點擊同樣只開 flyout 不改工具。 ──
    panel.setActiveTool(static_cast<int>(ToolId::Eraser));
    listener.lastToolId = -1;
    clickButton(*draw, {3, 3});
    if (listener.lastToolId != -1)
        return fail("clicking the already-active draw group re-fired the tool selection");
    flyout = findFlyout();
    if (flyout == nullptr || !flyout->isVisible())
        return fail("clicking the already-active draw group did not open the icon flyout");
    if (juce::ModalComponentManager::getInstance()->getNumModalComponents() != 0)
        return fail("the active-group flyout must never be a modal menu");
    // 再點一次主區（flyout 仍開著）：持續開啟且依舊不觸發工具選擇。
    clickButton(*draw, {3, 3});
    if (listener.lastToolId != -1 || findFlyout() == nullptr)
        return fail("re-clicking the active group closed the flyout or changed the tool");
    // Escape 關閉 flyout 的鍵盤輪詢依賴真實按鍵狀態，此處改用右鍵手勢驗證開啟不競態：
    // 對 Eraser 已活動的組按右鍵，僅重開 flyout、工具不變。
    {
        const auto now = juce::Time::getCurrentTime();
        const juce::Point<int> pos{3, 3};
        juce::MouseEvent rightClick(juce::Desktop::getInstance().getMainMouseSource(), pos.toFloat(),
                                    juce::ModifierKeys::rightButtonModifier, 0, 0, 0, 0, 0,
                                    draw, draw, now, pos.toFloat(), now, 1, false);
        juce::Component& asComponent = *draw;
        asComponent.mouseDown(rightClick);
        asComponent.mouseUp(rightClick);
    }
    if (listener.lastToolId != -1 || findFlyout() == nullptr)
        return fail("right-clicking the draw group changed the tool or failed to keep the flyout");
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    listener.lastToolId = -1;

    // ── 8. mix 開關：OpenDyne mix off 時 Draw 組排序不變；回退驗證於記憶 DrawNote 時重測。 ──
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    panel.setOpenDyneMode(true, false);
    if (!expectOrder({"Select", "Scissors", "PitchGroup", "DrawGroup", "VolumeEnvelope", "TimeTool", "Auto", "EQ"}))
        return fail("mix-off OpenDyne strip order mismatches the folded layout");
    if (!draw->getTooltip().contains(LOC(kEraser)))
        return fail("Eraser is a valid mix-off member and must be kept as the remembered sub-tool");
    // mix off 時 Eraser 不再是成員？Eraser 在 HandDraw/Eraser 子集中仍在；
    // 真正的回退驗證：記憶 DrawNote（僅 mix on 可用）在 mix off 下不應顯示。
    panel.setOpenDyneMode(true, true);
    panel.setActiveTool(static_cast<int>(ToolId::DrawNote));
    if (!draw->getToggleState() || !draw->getTooltip().contains(LOC(kTooltipDrawNote)))
        return fail("activating DrawNote did not make the draw group remember it");
    panel.setActiveTool(static_cast<int>(ToolId::Select));
    panel.setOpenDyneMode(true, false); // mix off：DrawNote/LineAnchor 不再是 Draw 組成員
    if (draw->getTooltip().contains(LOC(kTooltipDrawNote)))
        return fail("the draw group kept the unavailable DrawNote in mix-off mode");
    panel.setOpenDyneMode(false, false);
    if (!expectOrder({"Select", "DrawGroup", "TimeTool", "Auto", "EQ"}))
        return fail("returning to OpenTune did not restore the OpenTune strip order");
    if (panel.getPitchGridControl().isVisible() || pitch->isVisible() || scissors->isVisible() || envelope->isVisible())
        return fail("OpenDyne-only controls stayed visible after leaving OpenDyne");
    // 跨模式記憶：HandDraw 在 OpenTune 仍是合法成員，記憶值不應被模式切換抹掉。
    if (!draw->getTooltip().contains(LOC(kTooltipHandDraw)))
        return fail("the draw group lost its remembered HandDraw sub-tool across the mode switch");
    const auto tuneAuto = renderButton(*autoTune);
    if (tuneAuto.getWidth() == dyneAuto.getWidth() && tuneAuto.getHeight() == dyneAuto.getHeight()) {
        bool identical = true;
        for (int y = 0; y < tuneAuto.getHeight() && identical; ++y)
            for (int x = 0; x < tuneAuto.getWidth() && identical; ++x)
                identical = tuneAuto.getPixelAt(x, y) == dyneAuto.getPixelAt(x, y);
        if (identical)
            return fail("the AUTO button does not switch its SNAP/AUTO presentation with the mode");
    }
    std::puts("ParameterPanel tool strip: folded OpenTune/OpenDyne orders with pitch grid, "
              "getToolComponent group mapping, toggle/remembered sub-tool sync on setActiveTool, "
              "quick-switch clicks, badge menus and mode/mix/experimental switching.");
    return true;
}

} // namespace

static bool verifyEraserAtMovedRegionEdge()
{
    using namespace OpenTune;
    juce::Component eventTarget;
    InteractionState state;
    ViewMapper mapper;
    mapper.pixelsPerSecond = 100.0;
    mapper.pixelsPerSemitone = 4.0f;
    const ContentTimelineProjection projection{20.0, 1.0, 1.0, 1.0};
    const auto grid = TimeGridSnapshot::makeIdentity(3.0);
    std::vector<Note> notes(2);
    notes[0].startTime = 0.8;
    notes[0].endTime = 0.99;
    notes[1].startTime = 1.0;
    notes[1].endTime = 1.2;
    for (auto& note : notes)
        note.pitch = note.originalPitch = 440.0f;

    PianoRollToolHandler::Context ctx;
    ctx.getState = [&]() -> InteractionState& { return state; };
    ctx.getViewMapper = [&] { return mapper; };
    ctx.getPianoKeyWidth = [] { return 0; };
    ctx.contentOriginY = 0;
    ctx.grabKeyboardFocus = [] {};
    ctx.clearNoteDraft = [&] { state.noteDraft.clear(); };
    ctx.getNotesRevision = [] { return uint64_t{1}; };
    ctx.getContentProjection = [&] { return projection; };
    ctx.getActiveContentTimeGrid = [&] { return grid; };
    ctx.isEditingAraRegion = [] { return true; };
    ctx.getF0Timeline = [] { return F0Timeline(1, 100.0, 300); };
    ctx.getCommittedNotes = [&]() -> const std::vector<Note>& { return notes; };

    PianoRollToolHandler handler(std::move(ctx));
    handler.setTool(ToolId::Eraser);
    const juce::Point<float> pos{static_cast<float>(mapper.timeToX(20.0) + 1), mapper.freqToY(440.0f)};
    const auto now = juce::Time::getCurrentTime();
    handler.mouseDown(juce::MouseEvent(juce::Desktop::getInstance().getMainMouseSource(), pos,
        juce::ModifierKeys::leftButtonModifier, 0, 0, 0, 0, 0, &eventTarget, &eventTarget,
        now, pos, now, 1, false));
    if (state.eraser.noteIndices != std::vector<int>{1} || state.eraser.startFrame != 100) {
        std::fputs("Eraser did not clip notes and F0 to the moved ARA region\n", stderr);
        return false;
    }
    return true;
}

static bool verifyPitchOverviewNotes()
{
    const auto grid = OpenTune::TimeGridSnapshot::makeFromHandles({
        {1, 0.0, 0.0, OpenTune::HandleKind::ClipStart},
        {2, 2.0, 3.0, OpenTune::HandleKind::UserAdded},
        {3, 6.0, 6.0, OpenTune::HandleKind::ClipEnd}
    });
    if (!grid)
        return false;

    const OpenTune::ViewMapper coords;
    const OpenTune::PianoRollTimeMap map({10.0, 3.0, 2.0, 3.0}, *grid, coords);
    std::vector<OpenTune::Note> notes(5);
    notes[0].startTime = 0.5; notes[0].endTime = 1.0; notes[0].pitch = 330.0f;
    notes[1].startTime = 1.0; notes[1].endTime = 3.0; notes[1].pitch = 220.0f;
    notes[2].startTime = 2.0; notes[2].endTime = 2.5; notes[2].pitch = 440.0f;
    notes[2].pitchOffset = 12.0f;
    notes[3].startTime = 3.0; notes[3].endTime = 4.0; notes[3].pitch = 550.0f;
    notes[4].startTime = 4.7; notes[4].endTime = 5.0; notes[4].pitch = 660.0f;

    std::vector<float> pitches;
    const auto collect = [&](float pitch) { pitches.push_back(pitch); };
    OpenTune::visitOverviewNotePitches(notes, map, 11.0, 11.5, collect);
    if (pitches != std::vector<float>{coords.freqToMidi(220.0f), coords.freqToMidi(880.0f)}) {
        std::fputs("Pitch overview did not use stretched time and adjusted pitch\n", stderr);
        return false;
    }
    pitches.clear();
    OpenTune::visitOverviewNotePitches(notes, map, 9.0, 14.0, collect);
    if (pitches.size() != 3) {
        std::fputs("Pitch overview included notes outside the trimmed placement\n", stderr);
        return false;
    }
    return true;
}

int main()
{
    juce::ScopedJuceInitialiser_GUI gui;
    if (!verifyPitchOverviewNotes())
        return 1;
    if (!verifyMixedPitchControlReset())
        return 1;
    if (!verifyTimeToolNoteEdgeDrag())
        return 1;
    if (!verifyPlayheadSeekDisplay())
        return 1;
    if (!verifyEqPopupLayout())
        return 1;
    if (!verifyToolSelectionBar())
        return 1;
    if (!verifyNoteResetControls())
        return 1;
    if (!verifyParameterPanelToolStrip())
        return 1;
    const auto snapshot = makeSnapshot();
    if (!verifyResizeWithDisjointTransition())
        return 1;
    if (!verifyPitchTransitionGesture(snapshot))
        return 1;
    if (!verifyNotesWithoutAnalysis(snapshot))
        return 1;
    if (!verifyMovedPooledRegions(snapshot))
        return 1;
    if (!verifyAraWideNoteHit(snapshot))
        return 1;
    if (!verifyAraPlayheadClipFollow())
        return 1;
    if (!verifyAraClipActivation(snapshot))
        return 1;
    if (!verifyEraserAtMovedRegionEdge())
        return 1;
    if (!verifyVerticalZoom(snapshot))
        return 1;
    for (auto scheme : {AudioEditingScheme::Scheme::CorrectedF0Primary, AudioEditingScheme::Scheme::NotesPrimary})
        for (float scale : {1.0f, 1.25f})
            if (!verifyZoom(snapshot, scheme, scale))
                return 1;
    for (auto scheme : {AudioEditingScheme::Scheme::CorrectedF0Primary, AudioEditingScheme::Scheme::NotesPrimary}) {
        if (!verifyF0ZoomGeometry(snapshot, scheme))
            return 1;
        for (float scale : {1.0f, 1.25f})
            if (!verifyF0StripPixels(snapshot, scheme, scale))
                return 1;
    }
    if (!verifyPreheatDebtTiming(snapshot))
        return 1;
    if (!verifyEnergyFrameMapping())
    {
        std::fprintf(stderr, "energy gradient frame mapping mismatch\n");
        return 1;
    }
    if (!verifyWaveformPreheatColumnEndpoints())
    {
        std::fprintf(stderr, "waveform preheat column endpoints mismatch the renderer\n");
        return 1;
    }
    if (!verifyPlayheadHitIndex())
    {
        std::fprintf(stderr, "playhead hit index query mismatch\n");
        return 1;
    }
    if (!verifyLayeredDirty())
    {
        std::fprintf(stderr, "layered dirty invalidation mismatch\n");
        return 1;
    }
    if (!verifyEqCommitLayer())
    {
        std::fprintf(stderr, "real EQ commit layer isolation mismatch\n");
        return 1;
    }
    if (!verifyCameraDeltaLayering())
    {
        std::fprintf(stderr, "camera delta layering mismatch\n");
        return 1;
    }
    if (!verifyPlayheadHitCacheAndOwnership())
    {
        std::fprintf(stderr, "playhead hit cache/ownership mismatch\n");
        return 1;
    }
    std::puts("PianoRollZoomRenderTests passed (zoom gestures plus F0 cross-camera geometry and strips, "
              "OpenTune and OpenDyne, 1x and 1.25x; preheat debt timing; preheat column endpoints; "
              "playhead hit index and cache ownership; layered content/waveform dirty and camera delta).");
    return 0;
}
