/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-9-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

namespace juce::detail
{

struct StandardCachedComponentImage : public CachedComponentImage
{
    explicit StandardCachedComponentImage (Component& c) noexcept
        : owner (c)
    {
    }

    void paint (Graphics& g) override
    {
        // the device's pixels known and the transform only a scale and a move: the picture on them, copied (a
        // fractional scale otherwise draws it resampled)
        if (const auto t = g.getInternalContext().getTransformToDevice();
            t.has_value() && t->mat01 == 0.0f && t->mat10 == 0.0f && t->mat00 > 0.0f && t->mat11 > 0.0f)
        {
            paintAligned (g, *t);
            return;
        }

        scale = g.getInternalContext().getPhysicalPixelScaleFactor();
        auto compBounds = owner.getLocalBounds();
        auto imageBounds = compBounds * scale;

        if (image.isNull() || image.getBounds() != imageBounds)
        {
            auto tempImageType = g.getInternalContext().getPreferredImageTypeForTemporaryImages();
            image = Image (owner.isOpaque() ? Image::RGB
                                            : Image::ARGB,
                           jmax (1, imageBounds.getWidth()),
                           jmax (1, imageBounds.getHeight()),
                           ! owner.isOpaque(),
                           *tempImageType);
            image.setBackupEnabled (false);
            validArea.clear();
        }

        // If the cached image is outdated but cannot be backed-up, this indicates that the graphics
        // device holding the most recent copy of the cached image has gone away. Therefore, we've
        // effectively lost the contents of the cache, and we must repaint the entire component.
        if (auto ptr = image.getPixelData())
            if (auto* extensions = ptr->getBackupExtensions())
                if (extensions->needsBackup() && ! extensions->canBackup())
                    validArea.clear();

        if (! validArea.containsRectangle (compBounds))
        {
            Graphics imG (image);
            auto& lg = imG.getInternalContext();

            lg.addTransform (AffineTransform::scale (scale));

            for (auto& i : validArea)
                lg.excludeClipRectangle (i);

            if (! owner.isOpaque())
            {
                lg.setFill (Colours::transparentBlack);
                lg.fillRect (compBounds, true);
                lg.setFill (Colours::black);
            }

            owner.paintEntireComponent (imG, true);
        }

        validArea = compBounds;

        g.setColour (Colours::black.withAlpha (owner.getAlpha()));
        g.drawImageTransformed (image, AffineTransform::scale ((float) compBounds.getWidth()  / (float) imageBounds.getWidth(),
                                                               (float) compBounds.getHeight() / (float) imageBounds.getHeight()), false);
    }

    bool invalidateAll() override
    {
        validArea.clear();

        for (auto& a : aligned)
            a.validArea.clear();

        return true;
    }

    bool invalidate (const Rectangle<int>& area) override
    {
        validArea.subtract (area);

        for (auto& a : aligned)
            a.validArea.subtract (area);

        return true;
    }

    void releaseResources() override
    {
        image = Image();
        aligned.clear();
    }

private:
    /** A picture on the device's pixels: the pixels the component touches, painted at its offset within the first
        one (in 1/256 of a pixel), copied there without resampling
    */
    struct Aligned
    {
        Image image;
        RectangleList<int> validArea;
        Point<int> offset;
    };

    void paintAligned (Graphics& g, const AffineTransform& t)
    {
        const auto snap = [] (float v) { return std::round (v * 256.0f) / 256.0f; };
        const Point<float> origin (snap (t.getTranslationX()), snap (t.getTranslationY()));
        const Point<int> whole ((int) std::floor (origin.x), (int) std::floor (origin.y));
        const auto fraction = origin - whole.toFloat();
        const Point<int> offset (roundToInt (fraction.x * 256.0f), roundToInt (fraction.y * 256.0f));
        const auto compBounds = owner.getLocalBounds();
        const auto pixels = Rectangle<float> (fraction.x, fraction.y,
                                              snap ((float) compBounds.getWidth() * t.mat00),
                                              snap ((float) compBounds.getHeight() * t.mat11)).getSmallestIntegerContainer();
        const auto format = owner.isOpaque() ? Image::RGB : Image::ARGB;

        // one per offset (a move by a fraction of a pixel: another), the latest first: a scroll's steps don't paint
        // the component again (at 1.75 there are four offsets)
        auto it = std::find_if (aligned.begin(), aligned.end(), [&] (const Aligned& a)
        {
            return a.offset == offset && a.image.getFormat() == format
                && a.image.getWidth() == jmax (1, pixels.getRight()) && a.image.getHeight() == jmax (1, pixels.getBottom());
        });

        if (it == aligned.end())
        {
            Aligned a { Image (format, jmax (1, pixels.getRight()), jmax (1, pixels.getBottom()), true,
                               *g.getInternalContext().getPreferredImageTypeForTemporaryImages()), {}, offset };
            a.image.setBackupEnabled (false);
            aligned.insert (aligned.begin(), std::move (a));

            if (aligned.size() > maxAligned)
                aligned.pop_back();
        }
        else if (it != aligned.begin())
        {
            std::rotate (aligned.begin(), it, it + 1);
        }

        auto& a = aligned.front();

        if (auto ptr = a.image.getPixelData())
            if (auto* extensions = ptr->getBackupExtensions())
                if (extensions->needsBackup() && ! extensions->canBackup())
                    a.validArea.clear();

        if (! a.validArea.containsRectangle (compBounds))
        {
            Graphics imG (a.image);
            auto& lg = imG.getInternalContext();

            lg.addTransform (AffineTransform::scale (t.mat00, t.mat11).translated (fraction));

            for (auto& i : a.validArea)
                lg.excludeClipRectangle (i);

            // opaque: it fills the pixels it touches (none left unpainted, a neighbour's edge pixel shared); else
            // its edges covered as far as it reaches
            if (! owner.isOpaque())
            {
                lg.clipToRectangle (compBounds);
                lg.setFill (Colours::transparentBlack);
                lg.fillRect (compBounds, true);
                lg.setFill (Colours::black);
            }

            owner.paintEntireComponent (imG, true);
        }

        a.validArea = compBounds;

        // at a whole pixel (a 64th over it: the renderer's test for a plain copy truncates the transform's rounding
        // errors)
        g.setColour (Colours::black.withAlpha (owner.getAlpha()));
        g.drawImageTransformed (a.image, AffineTransform::translation (whole.toFloat() + Point<float> (1.0f / 64.0f, 1.0f / 64.0f))
                                                          .followedBy (t.inverted()), false);
    }

    static constexpr size_t maxAligned = 4;
    std::vector<Aligned> aligned;
    Image image;
    RectangleList<int> validArea;
    Component& owner;
    float scale = 1.0f;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (StandardCachedComponentImage)
};

} // namespace juce::detail
