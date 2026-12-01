#pragma once

#include <functional>

// Draws a WidgetTree.
//
// Kept apart from the tree itself so the layout rules stay testable without a
// Vulkan device. This half is the part that needs one.
//
// Textures come from the game's own Interface\ art through the existing asset
// path - read the BLP, upload it, hand ImGui the descriptor set - which is the
// same route the action bar already takes for its backpack button. Nothing new
// is shipped; it is the player's own install being drawn.

#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <vulkan/vulkan.h>

#include "ui/autocast_shine.hpp"
#include "ui/tooltip_layout.hpp"

struct ImDrawList;   // global, as ImGui declares it
struct ImFont;
struct ImVec2;

namespace wowee {
namespace pipeline { class AssetManager; }
namespace rendering { class VkContext; }

namespace ui {

class WidgetTree;
struct Widget;

class WidgetRenderer {
public:
    /// Whether an interface texture path loads, by the same rules as drawing
    /// (cached with the size query). Texture:SetTexture answers with it.
    bool interfaceTextureLoads(const std::string& path) {
        float w = 0.0f, h = 0.0f;
        return textureSize(path, w, h);
    }
    void initialize(pipeline::AssetManager* assets, rendering::VkContext* vkCtx);

    /// Directory on disk for an addon, by folder name in lower case, or empty.
    /// Interface\AddOns\<name>\... art is read from there rather than from
    /// the game archives, as the original client reads loose addon files.
    void setAddonDirectoryResolver(std::function<std::string(const std::string&)> resolver) {
        addonDirectory_ = std::move(resolver);
    }

    /// Lay the tree out for this screen and draw it. Safe to call with no
    /// device or assets - it simply does nothing, which is what the headless
    /// tests want.
    void render(WidgetTree& tree, float screenW, float screenH);

    /// The two halves of render(), for callers that need something to happen
    /// between them.
    ///
    /// Hit testing reads the rects layout() produces, so it has to run early -
    /// before the frame's clicks are resolved, or a frame that moved this frame
    /// is clicked where it used to be. Drawing has the opposite requirement:
    /// the interface sits over the world, and the world's overlays - the
    /// nameplates and the minimap's blips - go into the same ImGui background
    /// list this does, where whatever is added last is on top. Drawn from here
    /// the panels went down first and every nameplate in the world showed
    /// through the bags.
    void layout(WidgetTree& tree, float screenW, float screenH);
    void draw(WidgetTree& tree, float screenW, float screenH);

    /// What is on screen, and what should be but is not - the instrumentation
    /// the FrameXML transition is being carried out with. Draws nothing.
    void reportWidgetDiagnostics(WidgetTree& tree, const std::vector<const Widget*>& order,
                                 float s, float screenW, float screenH);

    /// Number of distinct textures resident. Cheap diagnostic; the cache never
    /// evicts, because Interface\ art is small, bounded and reused constantly.
    [[nodiscard]] size_t textureCount() const { return textures_.size(); }

    /// Whether the art at this path can be read and decoded at all, and how big
    /// it is. Public because it answers a question worth asking from outside:
    /// FrameXML naming art the assets do not carry is a blank where an icon
    /// should be, and nothing else reports it - the draw silently substitutes
    /// nothing and carries on.
    bool artResolves(const std::string& path, float& w, float& h) {
        return textureSize(path, w, h);
    }

    /// Resolve per-line font heights and faces from the tooltip's TextLeftN FontStrings.
    static void resolveTooltipLineFonts(const Widget& w, const WidgetTree& tree, float ppu);

private:
    /// Descriptor set for an Interface\ path, loading it on first use. Returns
    /// VK_NULL_HANDLE for anything missing, and remembers the failure so a
    /// mistyped path is not re-read every frame.
    VkDescriptorSet texture(const std::string& path, bool add = false, bool desaturated = false);
    /// Already-uploaded texture for a path, without triggering an upload.
    [[nodiscard]] VkDescriptorSet resident(const std::string& path, bool add = false,
                                           bool desaturated = false) const;

    /// scale is pixels per interface unit. The rect arrives in pixels, but a
    /// backdrop's insets and edge size are authored in units like everything
    /// else, so they have to make the same trip or a border comes out the
    /// wrong thickness on any display that is not 768 pixels tall.
    /// Sizes every tooltip to the lines it holds, before layout runs. A
    /// tooltip has no size until it has something to say.
    /// Give every unsized label the size of the text in it.
    ///
    /// A FontString with no <Size> takes the size of its string, as it does in
    /// WoW. Leaving it at zero lays it out to nothing and draws nothing, so the
    /// text is set, correct, and invisible - the player frame's level number
    /// read text="14" in a rect of 0x0.
    /// Gives a texture the dimensions of its own image on any axis nothing else
    /// decides. WoW's rule, and FrameXML depends on it - the friends list's
    /// status icon declares one anchor and no size whatsoever.
    /// Labels and textures, in one pass. See sizeArtAndText.
    void sizeArtAndText(WidgetTree& tree);
    void sizeTextureWidget(Widget* w);
    void sizeFontStringWidget(Widget* w, float pixelScale);
    void sizeTooltipWidget(Widget* w, ImFont* font, WidgetTree& tree);
    static TooltipLayout layoutTooltipLines(const Widget& w, float ppu);
    /// One row of text at the original's whole-pixel pen positions, top-left
    /// at (x, y) in pixels. Answers the pen x after it.
    float drawNativeRow(ImDrawList* dl, ImFont* font, const NativeTextMeasure& m, float x,
                        float y, const std::vector<WrapRun>& runs, uint32_t fallback,
                        float alpha, float pixelsPerUnit);
    /// How big the picture is, without uploading it. No Vulkan context needed:
    /// asking a file its dimensions does not require a GPU, and requiring one
    /// would put this beyond the reach of the headless harness.
    bool textureSize(const std::string& path, float& w, float& h);
    /// The bytes of a texture, with the extension and folder fallbacks applied.
    /// Shared by the upload and the size query so the two cannot look in
    /// different places.
    std::vector<uint8_t> readTextureFile(const std::string& path,
                                         std::string& resolvedOut);

    /// Labels whose glyphs are wider than the rect they were given.
    void reportOverflowingText(WidgetTree& tree);
    /// Labels holding a coin amount with a letter on the end of it.
    void reportLetteredAmounts(WidgetTree& tree);

    /// Draw a string that may carry WoW's inline colour markup, as runs, laid
    /// out by the original's rules at the whole pixel height nearest `size`.
    /// `pixelScale` is the widget's pixels per unit (inline picture sizes).
    /// `at` is the text box's top-left in pixels. The text wraps inside
    /// wrapWidth (pixels; zero for no wrapping) less `shadowPx` (shadowPixels)
    /// and each line is justified by placeTextLine in a box `boxWidth` wide -
    /// wrapWidth when negative. Lines are `lineHeightPx` apart, the pixel
    /// height when zero. Answers the height it drew, in pixels.
    float drawMarkupText(ImDrawList* dl, ImFont* font, float size, float pixelScale, ImVec2 at,
                        uint32_t fallback, float alpha, const std::string& text,
                        float wrapWidth = 0.0f, bool nonSpaceWrap = false,
                        const char* justifyH = nullptr, bool forceColor = false,
                        WidgetTree* linkSink = nullptr, uint32_t linkOwner = 0,
                        float gradientStart = -1.0f, float gradientLength = 0.0f,
                        float continuationIndent = 0.0f, float lineHeightPx = 0.0f,
                        float shadowPx = 0.0f, float boxWidth = -1.0f,
                        int outlinePixels = 0, bool allowPipeNewline = true,
                        size_t maxLines = 0, bool ellipsizeOverflow = false);
    /// A SimpleHTML page holding a document rather than a string: its blocks
    /// stacked down the frame, text justified per block and each picture on a
    /// line of its own. See simple_html.hpp.
    void drawSimpleHtml(ImDrawList* dl, WidgetTree& tree, const Widget& w,
                        float ws, float x0, float y0, float x1);
    /// Screen height and interface scale of the pass in flight, so a link rect
    /// can be filed in the coordinates the click will arrive in.
    float linkScreenH_ = 0.0f;
    float linkScale_ = 1.0f;
    void drawBackdrop(ImDrawList* dl, const Widget& w, float scale,
                      float x0, float y0, float x1, float y1);
    void drawStatusBar(ImDrawList* dl, const WidgetTree& tree, const Widget& w,
                       float x0, float y0, float x1, float y1);
    void drawSlider(ImDrawList* dl, const Widget& w,
                    float x0, float y0, float x1, float y1);
    /// One of a colour picker's four regions: the hue-saturation wheel, the
    /// brightness bar, or either thumb. None of them has art on disk - the
    /// wheel and the bar are generated from the colour `picker` holds, and the
    /// thumbs are placed by it rather than anchored, since where they belong is
    /// the answer rather than the question.
    void drawColorPicker(ImDrawList* dl, const WidgetTree& tree, const Widget& w,
                         const Widget& picker, float screenH,
                         float x0, float y0, float x1, float y1);
    void drawThumb(ImDrawList* dl, const Widget& w,
                   float x0, float y0, float x1, float y1);
    void drawCooldown(ImDrawList* dl, const Widget& w,
                      float x0, float y0, float x1, float y1);

    pipeline::AssetManager* assets_ = nullptr;
    rendering::VkContext* vkCtx_ = nullptr;
    std::unordered_map<std::string, VkDescriptorSet> textures_;
    std::function<std::string(const std::string&)> addonDirectory_;
    /// The cached set for a path, or null when nothing is cached for it -
    /// which is different from a cached kMissing, and both callers care.
    ///
    /// Here rather than through cacheKey because cacheKey returns a string by
    /// value, so the ordinary case copied the path onto the heap purely to
    /// look it up. The draw pass does that twice for every texture on screen,
    /// every frame.
    [[nodiscard]] const VkDescriptorSet* cachedTexture(const std::string& path,
                                                       bool add, bool desaturated = false) const;
    /// Image dimensions by path, including the ones that could not be read -
    /// stored as zero so a missing file is looked for once and not once a frame.
    std::unordered_map<std::string, std::pair<float, float>> textureSizes_;
    /// Everything outside the widgets that sizeArtAndText's results depend
    /// on. While it is unchanged only touched widgets need sizing again.
    struct SizingEnvironment {
        const WidgetTree* tree = nullptr;
        float uiScale = 0.0f;
        uint64_t fontGeneration = 0;
        float defaultFontSize = 0.0f;   ///< ImGui's, used by a label with no height
        bool hasAssets = false;
        bool operator==(const SizingEnvironment&) const = default;
    };
    SizingEnvironment sizedIn_;
    /// Which incarnation of ImGui's backend the cache above belongs to.
    uint32_t uiTextureGenerationSeen_ = 0;

    /// Lazily loaded Interface\Buttons\UI-AutoCastButton.m2 for pet autocast shine.
    bool autoCastShineLoaded_ = false;
    AutoCastShineModel autoCastShineModel_;
    std::vector<AutoCastShineSprite> autoCastShineScratch_;
};

} // namespace ui
} // namespace wowee
