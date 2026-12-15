#pragma once

#include <juce_graphics/juce_graphics.h>

namespace OpenTune {
namespace NeutralGray {

    // Neutral Gray - Melodyne-style flat mid-gray workspace.
    // Hue-free surfaces keep every element readable and reduce eye strain in
    // long sessions; colour is reserved for notes, pitch curves and focus.
    struct Colors
    {
        // Accent (notes, selection, focus)
        static const juce::uint32 PrimaryAccent = 0xFFD08A30;
        static const juce::uint32 Accent        = 0xFFE09A3E;
        static const juce::uint32 LightAccent   = 0xFFF0B868;

        // Surfaces, darkest to lightest
        static const juce::uint32 BackgroundDark   = 0xFF2B2B2D;
        static const juce::uint32 BackgroundMedium = 0xFF353538;
        static const juce::uint32 BackgroundLight  = 0xFF404044;

        static const juce::uint32 GradientTop    = 0xFF38383B;
        static const juce::uint32 GradientBottom = 0xFF28282A;

        static const juce::uint32 PanelBorder   = 0xFF56565B;
        static const juce::uint32 ButtonNormal  = 0xFF404044;
        static const juce::uint32 ButtonHover   = 0xFF4A4A4F;
        static const juce::uint32 ButtonPressed = 0xFF2E2E31;

        static const juce::uint32 BevelLight = 0xFF5A5A5F;
        static const juce::uint32 BevelDark  = 0xFF18181A;

        static const juce::uint32 TextPrimary   = 0xFFE8E8EA;
        static const juce::uint32 TextSecondary = 0xFFB2B2B6;
        static const juce::uint32 TextDisabled  = 0xFF7C7C82;

        // Piano roll: lighter than the chrome so the editing field leads
        static const juce::uint32 RollBackground = 0xFF3C3C40;
        static const juce::uint32 LaneC          = 0xFF4A4A4F;
        static const juce::uint32 GridLine       = 0xFF505055;

        static const juce::uint32 CorrectedF0 = 0xFF1E1E20;
        static const juce::uint32 ShadowTrack = 0x30E09A3E;

        static const juce::uint32 NoteBlock         = 0xFFC7843A;
        static const juce::uint32 NoteBlockBorder   = 0xFFE3A458;
        static const juce::uint32 NoteBlockSelected = 0xFFF0B060;

        static const juce::uint32 Playhead    = 0xFFE8E8EA;
        static const juce::uint32 StatusError = 0xFFE5534B;

        static const juce::uint32 WaveformFill = 0x66A9A9AE;

        static const juce::uint32 KnobBody      = 0xFF1F1F21;
        static const juce::uint32 KnobIndicator = 0xFFE8E8EA;

        static const juce::uint32 TimeActive   = 0xFFE8E8EA;
        static const juce::uint32 TimeInactive = 0xFF8A8A90;
    };

    struct Style
    {
        static constexpr float PanelRadius   = 10.0f;
        static constexpr float ControlRadius = 6.0f;
        static constexpr float FieldRadius   = 6.0f;

        static constexpr float StrokeThin         = 1.0f;
        static constexpr float StrokeThick        = 2.0f;
        static constexpr float FocusRingThickness = 2.0f;

        static constexpr float ShadowAlpha   = 0.20f;
        static constexpr int   ShadowRadius  = 10;
        static constexpr int   ShadowOffsetX = 0;
        static constexpr int   ShadowOffsetY = 3;

        static constexpr float GlowAlpha = 0.0f;

        static constexpr float CornerRadius = 10.0f;
    };

} // namespace NeutralGray
} // namespace OpenTune
