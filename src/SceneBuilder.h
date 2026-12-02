// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 Dov Grobgeld
#pragma once
//
// SceneBuilder.h - turns a parsed giv::SceneData into a VSG scene graph.
//
// Design (see plan / README for rationale):
//  - Marks are rendered with one instanced draw for the *entire* file:
//    a shared unit quad + per-instance (position, half-size, shape-mode)
//    and (color) vertex buffers, expanded in marks.vert and shaded in
//    marks.frag (SDF-ish circle/square, filled or stroked).
//  - Polylines/polygon outlines/ellipse outlines/quiver shafts are rendered
//    with one instanced draw for the entire file: per-segment (p0,p1),
//    (half-width, dash-on, dash-off, cumulative-length) and (color),
//    expanded in lines.vert, dashed in lines.frag.
//  - Filled polygons and arrow/quiver heads are flat-shaded triangle soup
//    in one more draw (fill.vert/fill.frag), ear-clipped on the CPU
//    (arrow/quiver heads are simple convex fans).
//  - Text is shaped by TextLayout (HarfBuzz/FriBidi/fontconfig) and drawn as
//    triangulated glyph outlines in the fill batch (see buildLabelTriangles).
//
#include "GivScene.h"
#include "ImagePluginHost.h"
#include "ImageTileManager.h"
#include "TextLayout.h"

#include <vsg/all.h>

#include <string>
#include <unordered_map>

namespace giv
{

// Carries the view's current world-units-per-screen-pixel scale to the
// marks/lines/fill vertex shaders, as a one-vec4 uniform buffer bound (as
// descriptor set 0) by every batch this builder produces.
//
// giv sizes marks, line widths and arrowheads in constant *device pixels*,
// not world units (see giv-data.cc default_mark_size/default_line_width and
// GivPainterCairo::set_line_width - cairo's CTM is left at identity), while
// our vertex shaders expand all of those in world space. Rather than
// recomputing every affected instance's world-space size on the CPU and
// re-uploading the instance buffers whenever the view zooms - O(number of
// marks/segments) work plus a full buffer transfer per zoom step, which
// dominated frame time on multi-million-point files - the buffers store the
// sizes in pixels and the shaders multiply by this single per-frame scalar.
//
// Marks with `$scale_marks 1` (giv's non-default do_scale_marks == TRUE) are
// excluded from that conversion: they keep a world-space size and grow and
// shrink with zoom. They're distinguished in the shader by the sign of the
// stored half-size - see marks.vert and SceneBuilder::build().
class ViewParams : public vsg::Inherit<vsg::Object, ViewParams>
{
public:
    // .x = world units per screen pixel; .y = force-opaque flag (giv's 'a'
    // key, do_no_transparency: forces every mark/line/fill color's alpha to
    // 1.0 in the shaders rather than its $color/alpha value); z/w unused (a
    // vec4 because std140 pads a uniform block's members to 16 bytes
    // anyway). .z = show-pixel-grid flag (giv's 'g' key, do_show_grid), read
    // by grid.vert.
    vsg::ref_ptr<vsg::vec4Array> value; // two vec4s: [0] = params above, [1].x = quiver zoom, .y = line width zoom, .z = alpha scale

    // Call once per frame - not just on zoom, see the implementation - with
    // the current world-units-per-pixel scale (assumed isotropic: x and y
    // scale equally since the view is always fit to the window aspect).
    void update(float worldPerPixel);

    // Toggled by the 'A' shortcut / View menu; takes effect on the next
    // update() call.
    void setForceOpaque(bool forceOpaque) { forceOpaque_ = forceOpaque; }
    bool forceOpaque() const { return forceOpaque_; }

    // Toggled by the 'G' shortcut / View menu; takes effect on the next
    // update() call. The grid only actually shows once the view is zoomed in
    // past giv's pixel_grid_min_zoom (see grid.vert).
    void setShowPixelGrid(bool show) { showPixelGrid_ = show; }
    bool showPixelGrid() const { return showPixelGrid_; }

    // Global size factor for the pixel-sized (non-$scale_marks) marks,
    // adjusted by Ctrl+left-drag; takes effect on the next update() call.
    // Read by marks.vert from .w.
    void setMarkZoom(float zoom) { markZoom_ = zoom; }
    float markZoom() const { return markZoom_; }

    // Live length factor for quiver arrows (Ctrl+left-drag, horizontal). The
    // quiver shafts/heads are built at ds.quiverScale; lines.vert/fill.vert
    // stretch them by this on top, so a drag needs no scene rebuild. Read
    // from the second vec4, .x.
    void setQuiverZoom(float zoom) { quiverZoom_ = zoom; }
    float quiverZoom() const { return quiverZoom_; }

    // Live factor for line widths (shafts, outlines, arrowhead size), second
    // vec4's .y (Ctrl+right-drag, horizontal).
    void setLineWidthZoom(float zoom) { lineWidthZoom_ = zoom; }
    float lineWidthZoom() const { return lineWidthZoom_; }

    // Transparency checkerboard under an image / SVG (checker.vert): 0 = off,
    // 1 = light shades, 2 = dark shades, >= 100 a flat colour
    // (100 + 7-bit r,g,b packed, see checker.vert). Second vec4's .w; takes effect on the
    // next update() call.
    void setCheckerboard(int mode) { checkerboard_ = mode; }
    int checkerboard() const { return checkerboard_; }

    // Global alpha multiplier for marks, lines and fills (result clamped to
    // 1; the 'A' force-opaque toggle still overrides), second vec4's .z.
    void setAlphaScale(float scale) { alphaScale_ = scale; }
    float alphaScale() const { return alphaScale_; }

private:
    float markZoom_ = 1.0f;
    float quiverZoom_ = 1.0f;
    float lineWidthZoom_ = 1.0f;
    float alphaScale_ = 1.0f;
    bool forceOpaque_ = false;
    bool showPixelGrid_ = false;
    int checkerboard_ = 0;
};

// Switches every loaded $image's texture sampler between nearest and
// linear filtering based on the current world-units-per-pixel scale,
// matching giv's own gtk_image_viewer zoom-dependent filter switch
// (gtk-image-viewer.c's view_changed(): scale_x < 1.0 -> bilinear, else
// -> nearest - "0-order interpolation" on zoom-in). Since a VkSampler's
// filter mode is baked in at creation, the switch is done by picking
// between two pre-built descriptor-set variants (one per sampler) via a
// vsg::Switch per image, rather than mutating a sampler in place. One
// world unit == one image pixel (giv's $image has no placement/
// calibration directives), so worldPerPixel <= 1 means each image pixel
// covers at least one screen pixel (zoomed in or at 1:1) -> nearest;
// worldPerPixel > 1 means the image is minified -> linear.
class ImageFilterAnimator : public vsg::Inherit<vsg::Object, ImageFilterAnimator>
{
public:
    std::vector<vsg::ref_ptr<vsg::Switch>> filterSwitches; // one per loaded image

    void update(float worldPerPixel);

private:
    float lastWorldPerPixel_ = -1.0f;
};

class SceneBuilder
{
public:
    explicit SceneBuilder(vsg::ref_ptr<vsg::Options> options);

    // Builds the full scene graph for `scene`. `shaderDir` is the directory
    // containing the precompiled marks/lines/fill .vert.spv/.frag.spv files.
    // `images` are the already-resolved-and-decoded $image references (see
    // ImagePluginHost), in the same order as `scene.images`; entries that
    // failed to load should simply be omitted by the caller. Each is drawn
    // as a textured quad, added to the scene graph *before* marks/lines/
    // fill/text so vector data always draws on top.
    //
    // Safe (and meant) to call repeatedly on the same SceneBuilder instance,
    // e.g. once per $image cycling step (VulkanViewport::switchToImage()):
    // the view-params/image-pipeline plumbing below is created once, lazily,
    // on the first call and reused (not recreated) on every later one, since
    // none of it depends on which image/dataset content is being shown -
    // only the per-call texture/descriptor set and vector-data instance
    // buffers actually need rebuilding. vsg::Viewer::compile() recognizes
    // already-compiled objects (same ref_ptr as a prior call) and skips
    // them, so reusing these across calls turns "recompile every Vulkan
    // pipeline" into "upload one new texture" for a plain image switch -
    // recreating the pipeline objects fresh each call (the original
    // behavior) made every next/previousImage() pay full graphics-pipeline
    // creation cost, which dominates a Vulkan frame's CPU-side setup time
    // far more than one texture upload does. Marks/fill/lines pipelines
    // are deliberately NOT cached this way (see the giv::SceneBuilder
    // members list) - whether they're even created depends on the current
    // call's dataset content (empty batch this call, non-empty last call),
    // so blindly caching them risks binding a pipeline with no matching
    // data buffers this time around; they're rebuilt each call as before.
    vsg::ref_ptr<vsg::Group> build(const SceneData& scene, const std::string& shaderDir,
                                    const std::vector<LoadedImage>& images = {});

    // Raw-sample images (sampleType != NONE) are shown by a shader that applies
    // the window, colormap and slice, so those change without a rebuild or a
    // texture upload. Valid after build(), for the first image only:
    //  - sampleParams(): the window + colormap uniform buffer; rewrite it with
    //    fillSampleParams() and dirty() it. Null if the image isn't raw samples.
    //  - setSampleSlice(): copies li.display.slice into the live texture of a
    //    volume (false if there is no such texture); the caller dirty()s
    //    sampleTexture().
    vsg::ref_ptr<vsg::vec4Array> sampleParams() const { return sampleParams_; }
    vsg::ref_ptr<vsg::Data> sampleTexture() const { return sampleTexture_; }
    static void fillSampleParams(vsg::vec4Array& out, const LoadedImage& li);
    bool setSampleSlice(const LoadedImage& li);

    // Valid after build(); non-null only if `images` was non-empty. Has one
    // child per loaded image (vsg::Switch::setSingleChildOn to cycle which
    // one is displayed - see giv's shift-Up/shift-Down image cycling).
    vsg::ref_ptr<vsg::Switch> imageSwitch() const { return imageSwitch_; }

    // Valid after build(); non-null only if the (first) image was flagged
    // `animated`: its texture, whose pixels the caller may overwrite and then
    // dirty() to show another frame.
    vsg::ref_ptr<vsg::ubvec4Array2D> animatedTexture() const { return animatedTexture_; }

    // Valid after build(); non-null only if the (first) image is too big for one texture and is shown as tiles
    // (see ImageTiles.h). The caller feeds it the view every frame - see ImageTileManager::update().
    vsg::ref_ptr<ImageTileManager> imageTiles() const { return imageTiles_; }

    // Valid after build(); non-null only if `images` was non-empty.
    vsg::ref_ptr<ImageFilterAnimator> imageFilterAnimator() const { return imageFilterAnimator_; }

    // Valid after build(); never null. Must be updated once per frame with
    // the view's current world-units-per-pixel scale.
    vsg::ref_ptr<ViewParams> viewParams() const { return viewParams_; }

    // A second scene graph geometrically identical to the one returned by
    // build(), but painted with one flat, non-antialiased "label color" per
    // dataset (dataset index + 1 packed into RGB) instead of its real color -
    // see labelColorFor() in SceneBuilder.cpp. Meant to be rendered
    // off-screen (see LabelPicker) so a single pixel readback under the
    // mouse cursor can be decoded back into a dataset index for the 'b'
    // balloon/tooltip feature, matching giv's label-image approach
    // (giv-widget.gob's w_label_image / GivPainterAgg::do_paint_by_index).
    // Valid after build(); never null, but may have no children if the
    // scene has no markable geometry.
    vsg::ref_ptr<vsg::Group> labelGraph() const { return labelGraph_; }

private:
    vsg::ref_ptr<vsg::Options> options_;
    vsg::ref_ptr<ViewParams> viewParams_;
    vsg::ref_ptr<vsg::Group> labelGraph_;
    vsg::ref_ptr<vsg::Switch> imageSwitch_;
    vsg::ref_ptr<ImageFilterAnimator> imageFilterAnimator_;
    vsg::ref_ptr<vsg::ubvec4Array2D> animatedTexture_;
    vsg::ref_ptr<ImageTileManager> imageTiles_;

    // Cached across build() calls - see build()'s doc comment above for why.
    // None of this depends on scene/image *content*, only on the shader
    // files (which never change at runtime), so it's safe to create once,
    // ever, per SceneBuilder instance and reuse indefinitely.
    vsg::ref_ptr<vsg::DescriptorSetLayout> viewParamsLayout_;
    vsg::ref_ptr<vsg::DescriptorSet> viewParamsSet_;
    vsg::ref_ptr<vsg::PipelineLayout> vectorPipelineLayout_;
    vsg::ref_ptr<vsg::BindDescriptorSet> bindViewParams_;
    vsg::ref_ptr<vsg::PipelineLayout> imagePipelineLayout_;
    vsg::ref_ptr<vsg::BindGraphicsPipeline> imageBind_;
    vsg::ref_ptr<vsg::PipelineLayout> samplesPipelineLayout_;
    vsg::ref_ptr<vsg::BindGraphicsPipeline> samplesBind_;
    vsg::ref_ptr<vsg::vec4Array> sampleParams_;
    vsg::ref_ptr<vsg::Data> sampleTexture_; // only for a volume (see setSampleSlice())
    static vsg::ref_ptr<vsg::Data> makeSampleTexture(const LoadedImage& li);
    vsg::ref_ptr<vsg::BindGraphicsPipeline> gridBind_;
    vsg::ref_ptr<vsg::BindGraphicsPipeline> checkerBind_;
    vsg::ref_ptr<vsg::Sampler> nearestSampler_;
    vsg::ref_ptr<vsg::Sampler> linearSampler_;
};

// One run of a text label's triangles, as offsets (y up, in the units of the
// label's em) from its anchor: span backgrounds first, then each piece's glyphs
// and underline/strikethrough strokes.
struct LabelPart
{
    std::vector<vsg::vec2> tris;
    bool hasColor = false;      // a colour set by markup; else the label's own
    vsg::vec4 color;            // (rgba, when hasColor)
    float alphaScale = 1.0f;    // markup alpha applied to the label's own colour
    bool isBackground = false;  // a span background (not drawn in the drop shadow)
};

// A label laid out with TextLayout and positioned the way giv does: numeric-
// keypad alignment `align` 1-9 of its logical box, `angle` radians clockwise on
// screen, optional Pango markup. Used for .giv text marks.
void buildLabelParts(const std::string& text, const FontSpec& font, double emPx, int align, double angle, bool markup,
                     std::vector<LabelPart>& out);

// Just the triangles of a plain label (for the caliper tool's distance readout).
void buildLabelTriangles(const std::string& text, const FontSpec& font, double emPx, int align, double angle,
                         std::vector<vsg::vec2>& out);

} // namespace giv
