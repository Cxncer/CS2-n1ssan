// n1ssan-dll / src/overlay/pill_art.cpp
//
// Draws the Armory's capsules with GDI+. The reference is one shape: a stadium
// filled with a saturated gradient, a soft halo around it, a glassy highlight and
// white text. The frame-rate pill puts the n1ssan mark, the frame rate and the
// frame time on that shape in purple; the loading pill puts one centred word on it
// and fills with the liquid progress bar. Same artwork, so the game and the web UI
// read as one object.
//
// Neither pill animates its outline: no band runs around it, and a bitmap is
// rebuilt only when what it shows changes. A moving outline in the corner of the
// eye for a whole session is noise, every recompose is a redraw on the render
// thread, and one stepped at a bitmap's pace reads as stutter rather than light.

#include "overlay/pill_art.h"

#include "overlay/n1ssan_mark.h"

#include <windows.h>
#include <gdiplus.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <memory>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
    using namespace Gdiplus;

    ULONG_PTR g_gdiplusToken = 0;
    Bitmap* g_mark = nullptr;

    // The white n1ssan mark, decoded once from the embedded PNG.
    void LoadMark()
    {
        if (g_mark)
            return;

        HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, kN1ssanMarkPngSize);
        if (!memory)
            return;

        void* destination = GlobalLock(memory);
        if (!destination)
        {
            GlobalFree(memory);
            return;
        }

        std::memcpy(destination, kN1ssanMarkPng, kN1ssanMarkPngSize);
        GlobalUnlock(memory);

        IStream* stream = nullptr;
        if (FAILED(CreateStreamOnHGlobal(memory, TRUE, &stream)) || !stream)
        {
            GlobalFree(memory);
            return;
        }

        Bitmap* mark = Bitmap::FromStream(stream);
        stream->Release();

        if (mark && mark->GetLastStatus() == Ok)
        {
            g_mark = mark;
            return;
        }

        delete mark;
    }

    // A stadium: every corner is half the height, which is what the reference
    // capsule's ends are.
    void AddCapsule(GraphicsPath& path, const RectF& box)
    {
        const REAL radius = box.Height / 2.0f;

        path.AddArc(box.X, box.Y, 2.0f * radius, 2.0f * radius, 180.0f, 90.0f);
        path.AddArc(box.X + box.Width - 2.0f * radius, box.Y,
            2.0f * radius, 2.0f * radius, 270.0f, 90.0f);
        path.AddArc(box.X + box.Width - 2.0f * radius, box.Y + box.Height - 2.0f * radius,
            2.0f * radius, 2.0f * radius, 0.0f, 90.0f);
        path.AddArc(box.X, box.Y + box.Height - 2.0f * radius,
            2.0f * radius, 2.0f * radius, 90.0f, 90.0f);
        path.CloseFigure();
    }

    // The capsule itself: a soft purple glow around it, its body, a white sheen
    // on the top half and a hairline rim.
    //
    // `liquidFill` below zero paints the frame-rate pill's solid purple body.
    // 0..1 paints the loading pill: the empty track with a gradient risen to
    // that height, the same liquid fill the desktop app shows while it works.
    //
    // The rim no longer carries a light running around it. That band cost a
    // full bitmap rebuild five times a second on the render thread, and stepped
    // at that rate it read as stutter instead of motion; the loading progress
    // is the liquid now, and the bitmap is rebuilt only when the level changes.
    void PaintShell(Graphics& g, const RectF& frame, float scale, float liquidFill)
    {
        const bool liquid = liquidFill >= 0.0f;

        GraphicsPath shell;
        AddCapsule(shell, frame);

        // Glow: one larger capsule of purple that fades to nothing at its edge,
        // so the pill lifts off whatever is behind it instead of being pasted
        // on. This is the reference's halo, in the counter's colour.
        {
            const float spread = 4.0f * scale < 2.0f ? 2.0f : 4.0f * scale;

            RectF glowFrame(frame.X - spread, frame.Y - spread,
                frame.Width + spread * 2.0f, frame.Height + spread * 2.0f);

            GraphicsPath glowPath;
            AddCapsule(glowPath, glowFrame);

            PathGradientBrush glow(&glowPath);
            glow.SetCenterColor(Color(130, 124, 58, 237));
            Color glowEdge[1] = { Color(0, 124, 58, 237) };
            INT glowCount = 1;
            glow.SetSurroundColors(glowEdge, &glowCount);
            g.FillPath(&glow, &glowPath);
        }

        if (!liquid)
        {
            // Body of the counter pill: violet at the top, deep purple at the
            // bottom. Translucent, so the game still reads through it.
            LinearGradientBrush body(frame,
                Color(240, 167, 139, 250),
                Color(242, 109, 40, 217),
                LinearGradientModeVertical);
            g.FillPath(&body, &shell);
        }
        else
        {
            // The empty track: the same capsule, drained. Dark enough that the
            // white label stays readable over a bright main menu.
            LinearGradientBrush track(frame,
                Color(198, 34, 24, 62),
                Color(212, 18, 12, 38),
                LinearGradientModeVertical);
            g.FillPath(&track, &shell);

            // The liquid: Apex's fill, green at its surface and deep purple at
            // its foot, the gradient stretching with the level so it reads as
            // one body of fluid rather than a coloured bar.
            float level = liquidFill < 0.0f ? 0.0f : liquidFill;
            if (level > 1.0f)
                level = 1.0f;

            const float risen = frame.Height * level;

            if (risen >= 1.0f)
            {
                const RectF fluid(frame.X, frame.Y + frame.Height - risen,
                    frame.Width, risen);

                g.SetClip(&shell);

                LinearGradientBrush fill(fluid,
                    Color(242, 20, 228, 100),
                    Color(236, 44, 14, 114),
                    LinearGradientModeForwardDiagonal);
                g.FillRectangle(&fill, fluid);

                // The surface: one light hairline where the fluid ends, the
                // inset highlight the desktop fill carries at its top edge.
                Pen surface(Color(120, 255, 255, 255), 1.0f);
                g.DrawLine(&surface, fluid.X, fluid.Y,
                    fluid.X + fluid.Width, fluid.Y);

                g.ResetClip();
            }
        }

        // A wide, soft highlight on the left third: the reference capsule is lit
        // from one end rather than evenly, which is what makes it read as glass
        // and not as a flat chip.
        {
            g.SetClip(&shell);

            GraphicsPath highlightPath;
            highlightPath.AddEllipse(frame.X - frame.Width * 0.15f,
                frame.Y - frame.Height * 0.55f,
                frame.Width * 0.85f, frame.Height * 1.9f);

            PathGradientBrush highlight(&highlightPath);
            highlight.SetCenterColor(Color(44, 255, 235, 255));
            Color highlightEdge[1] = { Color(0, 255, 235, 255) };
            INT highlightCount = 1;
            highlight.SetSurroundColors(highlightEdge, &highlightCount);
            g.FillPath(&highlight, &highlightPath);

            g.ResetClip();
        }

        // Glass: one white sheen brightest at the top edge and gone by the middle.
        {
            const RectF sheenFrame(frame.X + 1.0f, frame.Y + 1.0f,
                frame.Width - 2.0f, frame.Height * 0.46f);

            GraphicsPath sheenPath;
            AddCapsule(sheenPath, sheenFrame);

            g.SetClip(&shell);
            LinearGradientBrush sheen(sheenFrame,
                Color(26, 255, 255, 255),
                Color(0, 255, 255, 255),
                LinearGradientModeVertical);
            g.FillPath(&sheen, &sheenPath);
            g.ResetClip();
        }

        // Rim: a hairline in light lavender, so the edge holds on a bright wall
        // without drawing a second visible line.
        Pen rim(Color(190, 216, 190, 255), 1.0f);
        g.DrawPath(&rim, &shell);

    }

    bool ComposeCanvas(Bitmap& canvas, Graphics& g)
    {
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        g.SetCompositingQuality(CompositingQualityHighQuality);
        g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
        return canvas.GetLastStatus() == Ok && g.GetLastStatus() == Ok;
    }

    bool ReadBack(Bitmap& canvas, PillArt::Pill& out)
    {
        BitmapData data;
        const Rect lockRect(0, 0, out.width, out.height);
        if (canvas.LockBits(&lockRect, ImageLockModeRead, PixelFormat32bppPARGB, &data) != Ok)
            return false;

        out.pixels.assign((size_t)out.width * (size_t)out.height * 4, 0);

        const uint8_t* source = static_cast<const uint8_t*>(data.Scan0);
        const int stride = data.Stride;
        for (int y = 0; y < out.height; ++y)
        {
            const uint8_t* row = stride >= 0
                ? source + (size_t)y * (size_t)stride
                : source + (size_t)(out.height - 1 - y) * (size_t)(-stride);
            std::memcpy(out.pixels.data() + (size_t)y * (size_t)out.width * 4,
                row, (size_t)out.width * 4);
        }

        canvas.UnlockBits(&data);
        return true;
    }

    std::unique_ptr<Font> MakeFont(float size, bool bold)
    {
        std::unique_ptr<Font> font(new Font(L"Segoe UI Semibold",
            size, FontStyleRegular, UnitPixel));
        if (font->GetLastStatus() != Ok)
            font.reset(new Font(L"Segoe UI", size, bold ? FontStyleBold : FontStyleRegular, UnitPixel));
        if (font->GetLastStatus() != Ok)
            font.reset();
        return font;
    }

    bool MeasureText(const wchar_t* text, Font& font, float& width, float& height)
    {
        Bitmap probe(1, 1, PixelFormat32bppPARGB);
        Graphics measure(&probe);

        RectF bounds;
        if (measure.MeasureString(text, -1, &font, PointF(0.0f, 0.0f), &bounds) != Ok)
            return false;

        width = bounds.Width;
        height = bounds.Height;
        return true;
    }
}

namespace PillArt
{
    bool Startup()
    {
        if (g_gdiplusToken)
            return true;

        GdiplusStartupInput input;
        ULONG_PTR token = 0;
        if (GdiplusStartup(&token, &input, nullptr) != Ok)
            return false;

        g_gdiplusToken = token;
        LoadMark();
        return true;
    }

    bool Compose(int fps, float frameMs, float scale, Pill& out, bool spike)
    {
        if (!g_gdiplusToken)
            return false;

        wchar_t label[16];
        swprintf_s(label, L"%d", fps);

        wchar_t timeLabel[24];

        if (!std::isfinite(frameMs) || frameMs < 0.0f)
            frameMs = 0.0f;

        swprintf_s(timeLabel, L"~%dms", (int)std::lround(frameMs));

        const float padLeft = 10.0f * scale;
        const float padRight = 11.0f * scale;
        const float gapMark = 6.0f * scale;
        const float gapTime = 7.0f * scale;
        const float markSide = 15.0f * scale;
        const float height = 30.0f * scale;
        const float numberSize = 14.0f * scale;
        const float timeSize = 8.5f * scale;

        std::unique_ptr<Font> font = MakeFont(numberSize, true);
        std::unique_ptr<Font> timeFont = MakeFont(timeSize, false);
        if (!font || !timeFont)
            return false;

        float textWidth = 0.0f;
        float timeWidth = 0.0f;
        float ignoredHeight = 0.0f;

        if (!MeasureText(label, *font, textWidth, ignoredHeight) ||
            !MeasureText(timeLabel, *timeFont, timeWidth, ignoredHeight))
            return false;

        const float contentWidth =
            padLeft + markSide + gapMark + textWidth + gapTime + timeWidth + padRight + 3.0f;

        const int contentPx = (int)std::ceil(contentWidth);
        const int heightPx = (int)std::ceil(height);
        if (contentPx < 8 || heightPx < 8)
            return false;

        // Room around the capsule for the halo to fade into. The extra pixels are
        // transparent, so the caller only has to keep them on screen.
        const int margin = (int)std::ceil(10.0f * scale);
        const int width = contentPx + margin * 2;

        out.width = width;
        out.height = heightPx + margin * 2;

        Bitmap canvas(out.width, out.height, PixelFormat32bppPARGB);
        if (canvas.GetLastStatus() != Ok)
            return false;

        {
            Graphics g(&canvas);
            if (!ComposeCanvas(canvas, g))
                return false;

            const RectF frame((float)margin, (float)margin,
                (float)contentPx, (float)heightPx);

            // Below zero: the solid counter body, with no liquid in it.
            PaintShell(g, frame, scale, -1.0f);

            if (g_mark)
            {
                const float top = frame.Y + (frame.Height - markSide) / 2.0f;
                g.DrawImage(g_mark, RectF(frame.X + padLeft, top, markSide, markSide));
            }

            StringFormat format;
            format.SetAlignment(StringAlignmentNear);
            format.SetLineAlignment(StringAlignmentCenter);
            format.SetFormatFlags(StringFormatFlagsNoWrap);

            float cursor = frame.X + padLeft + markSide + gapMark;

            {
                // Amber while a recent frame ran long, white otherwise: the same
                // signal as the [perf-spike] log line, visible in game.
                SolidBrush number(spike ? Color(255, 244, 178, 74) : Color(255, 255, 255, 255));

                const RectF box(cursor, frame.Y, textWidth + 2.0f, frame.Height);
                g.DrawString(label, -1, font.get(), box, &format, &number);
                cursor += textWidth + 2.0f + gapTime;
            }

            {
                // The frame time is secondary: dim grey, small, after the number.
                SolidBrush dim(Color(205, 226, 214, 255));

                const RectF box(cursor, frame.Y, timeWidth + 2.0f, frame.Height);
                g.DrawString(timeLabel, -1, timeFont.get(), box, &format, &dim);
            }
        }

        return ReadBack(canvas, out);
    }

    bool ComposeLoading(float scale, Pill& out, float fill)
    {
        if (!g_gdiplusToken)
            return false;

        static const wchar_t* label = L"Loading...";

        const float fontSize = 15.0f * scale;
        const float padX = 28.0f * scale;
        const float height = 46.0f * scale;

        std::unique_ptr<Font> font = MakeFont(fontSize, true);
        if (!font)
            return false;

        float textWidth = 0.0f;
        float ignoredHeight = 0.0f;
        if (!MeasureText(label, *font, textWidth, ignoredHeight))
            return false;

        const int contentPx = (int)std::ceil(padX * 2.0f + textWidth + 4.0f);
        const int heightPx = (int)std::ceil(height);
        if (contentPx < 8 || heightPx < 8)
            return false;

        const int margin = (int)std::ceil(13.0f * scale);
        const int width = contentPx + margin * 2;

        out.width = width;
        out.height = heightPx + margin * 2;

        Bitmap canvas(out.width, out.height, PixelFormat32bppPARGB);
        if (canvas.GetLastStatus() != Ok)
            return false;

        {
            Graphics g(&canvas);
            if (!ComposeCanvas(canvas, g))
                return false;

            const RectF frame((float)margin, (float)margin,
                (float)contentPx, (float)heightPx);

            PaintShell(g, frame, scale, fill);

            StringFormat format;
            format.SetAlignment(StringAlignmentCenter);
            format.SetLineAlignment(StringAlignmentCenter);
            format.SetFormatFlags(StringFormatFlagsNoWrap);

            SolidBrush text(Color(255, 255, 255, 255));
            g.DrawString(label, -1, font.get(), frame, &format, &text);
        }

        return ReadBack(canvas, out);
    }

    bool ComposeVersion(const char* text, float scale, Pill& out)
    {
        if (!g_gdiplusToken || !text || !*text)
            return false;

        wchar_t label[128];
        if (MultiByteToWideChar(CP_UTF8, 0, text, -1, label, 128) <= 0)
            return false;

        // Smaller than the pill text: this is a build stamp, not HUD.
        const float fontSize = 10.0f * scale;

        std::unique_ptr<Font> font = MakeFont(fontSize, true);
        if (!font)
            return false;

        float textWidth = 0.0f;
        float textHeight = 0.0f;
        if (!MeasureText(label, *font, textWidth, textHeight))
            return false;

        const int pad = (int)std::ceil(2.0f * scale);
        const int width = (int)std::ceil(textWidth) + pad * 2 + 2;
        const int heightPx = (int)std::ceil(textHeight) + pad * 2;

        if (width < 8 || heightPx < 8)
            return false;

        Bitmap canvas(width, heightPx, PixelFormat32bppPARGB);
        if (canvas.GetLastStatus() != Ok)
            return false;

        {
            Graphics g(&canvas);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
            g.SetCompositingQuality(CompositingQualityHighQuality);
            g.SetPixelOffsetMode(PixelOffsetModeHalf);

            StringFormat format;
            format.SetAlignment(StringAlignmentNear);
            format.SetLineAlignment(StringAlignmentCenter);
            format.SetFormatFlags(StringFormatFlagsNoWrap);

            const RectF box((float)pad, (float)pad,
                (float)width - pad * 2, (float)heightPx - pad * 2);

            // One dark shadow one pixel down-right: over a bright wall or the
            // sky the white on its own disappears, and the stamp has to stay
            // readable in a screenshot. A full outline smeared the glyphs at
            // this size, so it stays a single offset.
            SolidBrush shadow(Color(200, 0, 0, 0));
            g.DrawString(label, -1, font.get(),
                RectF(box.X + 1.0f, box.Y + 1.0f, box.Width, box.Height), &format, &shadow);

            SolidBrush white(Color(240, 255, 255, 255));
            g.DrawString(label, -1, font.get(), box, &format, &white);
        }

        out.width = width;
        out.height = heightPx;
        return ReadBack(canvas, out);
    }
}
