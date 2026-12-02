// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
// Off-screen export (File > Export / the json-rpc export_image call).
#include "IndexedPngWriter.h"
#include "UITestDriver.h"

#include "qt/VulkanViewport.h"

#include <QDir>
#include <gtest/gtest.h>

using givqt::VulkanViewport;

class UIExport : public ::testing::Test
{
protected:
    UITestDriver ui;
    QString out(const char* name) { return QDir(UITestDriver::scratchDir()).filePath(name); }
};

TEST_F(UIExport, FitExportHasRequestedSizeAndContent)
{
    ASSERT_TRUE(ui.loadGivText("$background white\n$color red\n$polygon\n-5 -5\n5 -5\n5 5\n-5 5\n-5 -5\n"));
    VulkanViewport::ExportView view; // Fit
    QString err;
    ASSERT_TRUE(ui.viewport()->exportImage(out("fit.png"), 320, 200, view, &err)) << qPrintable(err);
    QImage img(out("fit.png"));
    ASSERT_FALSE(img.isNull());
    EXPECT_EQ(img.width(), 320);
    EXPECT_EQ(img.height(), 200);
    // The content is fit into the export: centre is red, a corner is background.
    EXPECT_TRUE(UITestDriver::isColorNear(img.pixel(160, 100), qRgb(255, 0, 0)));
    EXPECT_GT(UITestDriver::countPixels(img, qRgb(255, 255, 255)), 100);
}

TEST_F(UIExport, ExplicitViewZoomsIn)
{
    ASSERT_TRUE(ui.loadGivText("$background white\n$color red\n$polygon\n-5 -5\n5 -5\n5 5\n-5 5\n-5 -5\n"));
    VulkanViewport::ExportView view;
    view.kind = VulkanViewport::ExportView::Kind::Explicit;
    view.scale = 100.0; // the 10-unit square is far bigger than the 100x100 image
    view.centerX = 0;
    view.centerY = 0;
    ASSERT_TRUE(ui.viewport()->exportImage(out("zoom.png"), 100, 100, view));
    QImage img(out("zoom.png"));
    ASSERT_FALSE(img.isNull());
    EXPECT_EQ(UITestDriver::countPixels(img, qRgb(255, 0, 0)), 100 * 100);
}

TEST_F(UIExport, ExportToBadPathFails)
{
    ASSERT_TRUE(ui.loadGivText("0 0\n1 1\n"));
    QString err;
    EXPECT_FALSE(ui.viewport()->exportImage("/nonexistent-dir/x.png", 50, 50, {}, &err));
    EXPECT_FALSE(err.isEmpty());
}

// An indexed PNG of every bit depth reaches the screen through the GPU's palette lookup (the packed rows are
// unpacked by the fragment shader). A 1-pixel-wide pattern over odd widths - rows that end mid-byte - hits every
// bit/nibble position, so a bit-order or row-padding error shows as wrong pixels, not just wrong edges.
TEST_F(UIExport, IndexedPngRendersPixelExactAtEveryBitDepth)
{
    for (int bits : {1, 2, 4, 8})
        for (int w : {3, 37, 211})
        {
            const int h = 19, colours = 1 << bits;
            std::vector<std::array<uint8_t, 3>> palette;
            for (int i = 0; i < colours; ++i)
                palette.push_back({static_cast<uint8_t>(colours > 1 ? i * 255 / (colours - 1) : 0), static_cast<uint8_t>((i * 97 + 101) % 256),
                                   static_cast<uint8_t>((255 - i * 29) & 255)});
            const auto pattern = [&](int x, int y) { return static_cast<unsigned>((x * 7 + y * 3 + x * y / 5) % colours); };
            const QString name = QString("indexed_%1bit_%2.png").arg(bits).arg(w);
            const std::string path = writeIndexedPng(name.toStdString(), bits, w, h, palette, false, pattern, UITestDriver::scratchDir().toStdString());
            ASSERT_TRUE(ui.load(path)) << qPrintable(ui.error());

            VulkanViewport::ExportView view;
            view.kind = VulkanViewport::ExportView::Kind::ActualPixels; // one screen pixel per image pixel
            QString err;
            ASSERT_TRUE(ui.viewport()->exportImage(out(qPrintable(QString("idx_%1_%2.png").arg(bits).arg(w))), w, h, view, &err)) << qPrintable(err);
            const QImage img(out(qPrintable(QString("idx_%1_%2.png").arg(bits).arg(w))));
            ASSERT_EQ(img.width(), w);
            ASSERT_EQ(img.height(), h);
            int wrong = 0;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x)
                {
                    const auto& c = palette[pattern(x, y)];
                    const QRgb got = img.pixel(x, y);
                    if (qRed(got) != c[0] || qGreen(got) != c[1] || qBlue(got) != c[2]) ++wrong;
                }
            EXPECT_EQ(wrong, 0) << bits << "-bit, width " << w << ": " << wrong << " of " << w * h << " pixels differ";
        }
}
