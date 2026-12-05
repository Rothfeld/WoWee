#include <imgui_internal.h>
#include <cstring>
#include "ui/widget_renderer.hpp"
#include "ui/text_markup.hpp"
#include "ui/simple_html.hpp"
#include "ui/link_hit.hpp"
#include "ui/text_wrap.hpp"
#include "ui/edit_caret.hpp"
#include "ui/native_text_metrics.hpp"
#include "ui/native_pixel_rules.hpp"
#include "ui/tooltip_layout.hpp"
#include "ui/message_frame_layout.hpp"
#include "ui/font_string_sizing.hpp"
#include <deque>
#include <set>

#include "ui/widget_tree.hpp"
#include "ui/framexml_takeover.hpp"
#include "pipeline/asset_manager.hpp"
#include "pipeline/blp_loader.hpp"
#include "pipeline/m2_loader.hpp"
#include "stb_image.h"
#include <filesystem>
#include <fstream>
#include "rendering/vk_context.hpp"
#include "core/app_clock.hpp"
#include "core/env_flag.hpp"
#include "core/frame_stage_times.hpp"
#include "ui/interface_fonts.hpp"
#include "core/logger.hpp"

#include "imgui.h"
#include <imgui_impl_vulkan.h>
#include <cassert>

#include <algorithm>
#include <chrono>
#include <cfloat>
#include <cstdlib>
#include <cmath>
#include <array>
#include <map>
#include <string>
#include <vector>

namespace wowee {
namespace ui {

namespace {

/// A path that resolved to nothing. Stored rather than retried, so one bad
/// SetTexture in an addon does not read a missing file every frame forever.
constexpr VkDescriptorSet kMissing = VK_NULL_HANDLE;

uint32_t packColor(const float rgba[4], float alpha) {
    auto ch = [](float v) {
        return static_cast<uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    return IM_COL32(ch(rgba[0]), ch(rgba[1]), ch(rgba[2]), ch(rgba[3] * alpha));
}

/// Corner colours upper-left, upper-right, lower-right, lower-left: the
/// widget's gradient when it has one, its vertex colour otherwise.
std::array<ImU32, 4> cornerColors(const ui::Widget& w, float alpha) {
    const ImU32 flat = packColor(w.color, alpha);
    if (!w.hasGradient) return {flat, flat, flat, flat};
    const ImU32 lo = packColor(w.gradientMin, alpha);
    const ImU32 hi = packColor(w.gradientMax, alpha);
    // VERTICAL: min at the bottom. HORIZONTAL: min at the left.
    return w.gradientVertical ? std::array<ImU32, 4>{hi, hi, lo, lo}
                              : std::array<ImU32, 4>{lo, hi, hi, lo};
}

/// A textured quad with a colour per corner. Corners and UVs go round the
/// rect: upper-left, upper-right, lower-right, lower-left.
void addImageQuadColors(ImDrawList* dl, ImTextureID tex, const ImVec2 (&p)[4],
                        const ImVec2 (&uv)[4], const std::array<ImU32, 4>& col) {
    dl->PushTextureID(tex);
    dl->PrimReserve(6, 4);
    const auto base = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
    for (int i = 0; i < 4; ++i) dl->PrimWriteVtx(p[i], uv[i], col[i]);
    for (const int i : {0, 1, 2, 0, 2, 3}) dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + i));
    dl->PopTextureID();
}


/// WoW's inline markup, split into runs of text that share a colour.
///
using TextRun = wowee::ui::WrapRun;
using wowee::ui::parseMarkup;

/// The same string with every escape taken out, for measuring.
std::string strippedText(const std::string& in) {
    std::string out;
    for (const TextRun& r : parseMarkup(in)) out += r.text;
    return out;
}

} // namespace

void WidgetRenderer::initialize(pipeline::AssetManager* assets,
                                rendering::VkContext* vkCtx) {
    assets_ = assets;
    vkCtx_ = vkCtx;
}

// Grayscale variants own their texels; the decoded source and colored variant
// remain unchanged when another widget uses the same atlas.
static std::string cacheKey(const std::string& path, bool add, bool desaturated = false) {
    return path + (add ? "|add" : "") + (desaturated ? "|gray" : "");
}

const VkDescriptorSet* WidgetRenderer::cachedTexture(const std::string& path,
                                                     bool add, bool desaturated) const {
    // Only additive or grayscale variants need a suffixed key. Ordinary
    // textures look the path up directly and allocate nothing.
    auto it = (add || desaturated) ? textures_.find(cacheKey(path, add, desaturated)) : textures_.find(path);
    return (it == textures_.end()) ? nullptr : &it->second;
}

VkDescriptorSet WidgetRenderer::resident(const std::string& path, bool add, bool desaturated) const {
    if (path.empty()) return kMissing;
    const VkDescriptorSet* set = cachedTexture(path, add, desaturated);
    return set ? *set : kMissing;
}

std::vector<uint8_t> WidgetRenderer::readTextureFile(const std::string& path,
                                                     std::string& resolvedOut) {
    if (!assets_ || path.empty()) return {};

    // Interface\AddOns\<name>\...: a loose file in that addon's folder, as the
    // original client loads addon art. Without an extension, .blp then .tga.
    {
        std::string lower = path;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::replace(lower.begin(), lower.end(), '/', '\\');
        constexpr std::string_view kAddons = "interface\\addons\\";
        if (addonDirectory_ && lower.starts_with(kAddons)) {
            const size_t nameEnd = lower.find('\\', kAddons.size());
            if (nameEnd == std::string::npos) return {};
            const std::string dir = addonDirectory_(lower.substr(kAddons.size(), nameEnd - kAddons.size()));
            if (dir.empty()) return {};
            std::string rest = path.substr(nameEnd + 1);
            std::replace(rest.begin(), rest.end(), '\\', '/');
            const bool hasExt = rest.size() > 4 && rest[rest.size() - 4] == '.';
            const std::vector<std::string> candidates = hasExt
                ? std::vector<std::string>{rest}
                : std::vector<std::string>{rest + ".blp", rest + ".tga"};
            for (const auto& candidate : candidates) {
                // Case-insensitive walk: addons name their files however
                // Windows let them, and the folder on disk keeps its own case.
                std::filesystem::path at(dir);
                std::error_code ec;
                bool found = true;
                for (const auto& part : std::filesystem::path(candidate)) {
                    std::string want = part.string();
                    for (char& c : want) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    bool matched = false;
                    for (const auto& entry : std::filesystem::directory_iterator(at, ec)) {
                        std::string have = entry.path().filename().string();
                        for (char& c : have) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (have == want) { at = entry.path(); matched = true; break; }
                    }
                    if (!matched) { found = false; break; }
                }
                if (!found || !std::filesystem::is_regular_file(at, ec)) continue;
                std::ifstream in(at, std::ios::binary);
                std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                resolvedOut = at.string();
                return bytes;
            }
            return {};
        }
    }
    // Addons write "Interface\\Foo\\Bar" without the extension as often as with
    // it, and the real client accepts both.
    std::string resolved = path;
    auto endsWith = [&resolved](const char* ext) {
        if (resolved.size() <= 4) return false;
        const size_t at = resolved.size() - 4;
        for (size_t i = 0; i < 4; ++i) {
            if (std::tolower(static_cast<unsigned char>(resolved[at + i])) != ext[i]) {
                return false;
            }
        }
        return true;
    };
    // .tga means .blp. Blizzard's own markup still names 33 files that way -
    // the world map's quest icons and small frame edges, the login screen's
    // rating art - and no .tga has shipped in the archives since long before
    // 3.3.5. The real client accepts the name and loads the BLP beside it;
    // taking the extension at its word left every one of those blank, which
    // looks exactly like art nobody meant to draw.
    if (endsWith(".tga")) resolved.replace(resolved.size() - 4, 4, ".blp");
    else if (!endsWith(".blp")) resolved += ".blp";

    auto data = assets_->readFile(resolved);
    if (data.empty()) {
        // The interface is WotLK's; the assets are whichever expansion this
        // install carries, and the two do not always agree on a folder. The
        // quest icon is the one that differs here - FrameXML asks for
        // Interface\GossipFrame\AvailableQuestIcon, which is where 3.3.5 keeps
        // it, and this install has Interface\Gossip\. Retried rather than
        // aliased at extraction time, because the extractor preserves the
        // paths its MPQs use and is right to.
        static constexpr struct { const char* from; const char* to; } kFolders[] = {
            {.from = "gossipframe\\", .to = "gossip\\"},
        };
        std::string lower = resolved;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const auto& swap : kFolders) {
            const size_t at = lower.find(swap.from);
            if (at == std::string::npos) continue;
            std::string alt = resolved;
            alt.replace(at, std::strlen(swap.from), swap.to);
            data = assets_->readFile(alt);
            if (!data.empty()) { resolved = alt; break; }
        }
    }
    resolvedOut = resolved;
    return data;
}

/// Decode interface art by its resolved file: TGA (addon folders) through
/// stb_image, everything else as BLP.
static pipeline::BLPImage decodeInterfaceImage(const std::vector<uint8_t>& data, const std::string& resolved) {
    std::string ext = resolved.size() > 4 ? resolved.substr(resolved.size() - 4) : "";
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != ".tga") return pipeline::BLPLoader::load(data);
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(data.data(), static_cast<int>(data.size()), &w, &h, &channels, 4);
    pipeline::BLPImage image;
    if (!pixels) {
        LOG_WARNING("TGA decode failed: ", resolved, ": ", stbi_failure_reason());
        return image;
    }
    image.width = w;
    image.height = h;
    image.data.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
    stbi_image_free(pixels);
    return image;
}

VkDescriptorSet WidgetRenderer::texture(const std::string& path, bool add, bool desaturated) {
    const std::string key = cacheKey(path, add, desaturated);
    auto it = textures_.find(key);
    if (it != textures_.end()) return it->second;
    if (!assets_ || !vkCtx_ || path.empty()) return kMissing;

    std::string resolved;
    auto data = readTextureFile(path, resolved);
    if (data.empty()) {
        LOG_WARNING("Widget texture not found: ", path);
        textures_[key] = kMissing;
        return kMissing;
    }
    auto image = decodeInterfaceImage(data, resolved);
    if (!image.isValid()) {
        LOG_WARNING("Widget texture unreadable: ", resolved);
        textures_[key] = kMissing;
        return kMissing;
    }
    if (desaturated) {
        for (size_t i = 0; i < image.data.size(); i += 4) {
            const uint8_t gray = static_cast<uint8_t>(std::lround(
                .299f * image.data[i] + .587f * image.data[i + 1] + .114f * image.data[i + 2]));
            image.data[i] = image.data[i + 1] = image.data[i + 2] = gray;
        }
    }
    VkDescriptorSet set = vkCtx_->uploadImGuiTexture(image.data.data(),
                                                     image.width, image.height);
    textures_[key] = set;
    return set;
}


bool WidgetRenderer::textureSize(const std::string& path, float& w, float& h) {
    if (path.empty()) return false;
    auto known = textureSizes_.find(path);
    if (known != textureSizes_.end()) {
        if (known->second.first <= 0.0f) return false;   // looked up, no good
        w = known->second.first;
        h = known->second.second;
        return true;
    }
    // Deliberately no vkCtx_ here. Asking how big a picture is does not need a
    // GPU, and tying it to one would mean the headless harness could never
    // check any of this - which is what kept this fix unwritten.
    std::string resolved;
    auto data = readTextureFile(path, resolved);
    if (data.empty()) { textureSizes_[path] = {0.0f, 0.0f}; return false; }
    const auto image = decodeInterfaceImage(data, resolved);
    if (!image.isValid() || image.width == 0 || image.height == 0) {
        textureSizes_[path] = {0.0f, 0.0f};
        return false;
    }
    w = static_cast<float>(image.width);
    h = static_cast<float>(image.height);
    textureSizes_[path] = {w, h};
    return true;
}

/// A texture with nothing else to go on is as big as its own picture.
///
/// WoW sizes a region from its image when neither a <Size> nor a pair of
/// opposing anchors says otherwise, and FrameXML leans on it: the status icon
/// beside the friends list's dropdown carries one LEFT anchor and no size at
/// all, so without this it is a region zero by zero and the player's online
/// status never appears.
///
/// Only the axis that has nothing. A texture given a width by two anchors and
/// left open vertically keeps the width and takes only the height, which is how
/// a stretched border piece is meant to work.
/// One texture, sized from its own image. See sizeArtAndText.
void WidgetRenderer::sizeTextureWidget(Widget* w) {
    if (!assets_) return;
    if (w->texturePath.empty()) return;
    // A texture with no anchors at all fills its parent, and that rule is
    // older and stronger than this one. Sizing it from its image instead
    // takes every portrait ring, action button icon and bag slot off the
    // frame it is meant to cover and leaves it at whatever the artist
    // happened to save the file at, centred - which warps the entire
    // interface. Reported from a screenshot within minutes of this pass
    // existing.
    //
    // SetAllPoints needs no such guard: it lays down two opposing corners,
    // so the span test below already sees a size and stands aside.
    if (w->anchors.empty()) return;
    // Button art has its own rule and it is the stronger one: it fills the
    // button on any axis its anchors leave open. Sizing it from its image
    // instead made InterfaceOptionsFrameTab's highlight 32 tall on a 24
    // tall tab, overhanging it by eight. The two rules answer the same
    // question, so only one of them may run.
    if (w->buttonArt != ButtonArt::None) return;
    // Anything it already knows about itself wins. Two opposing anchors
    // are a statement about size just as much as <Size> is, so a piece
    // stretched between two others must not be pulled back to its file's
    // dimensions - that is exactly the scroll bar middle, which would stop
    // stretching and become 31 by 256.
    const bool spanX = anchorsSpanAxis(w->anchors, true);
    const bool spanY = anchorsSpanAxis(w->anchors, false);
    const bool needsW = w->width <= 0.0f && !spanX;
    const bool needsH = w->height <= 0.0f && !spanY;
    if (!needsW && !needsH) return;
    float iw = 0.0f, ih = 0.0f;
    if (!textureSize(w->texturePath, iw, ih)) return;
    if (needsW) w->width = iw;
    if (needsH) w->height = ih;
}

/// One label, sized from its own text. See sizeArtAndText.
void WidgetRenderer::sizeFontStringWidget(Widget* w, float pixelScale) {
    sizeFontStringLayout(w, pixelScale);
}

/// One tooltip, sized from its own lines - and the lines placed with it.
///
/// This one writes to widgets other than its own: it anchors and sizes
/// each TextLeft font string the tooltip owns. That is why tooltips are
/// still a pass of their own rather than folded into sizeArtAndText -
/// every tooltip has to have placed its lines before any font string is
/// measured, or a line whose id fell below its tooltip's would be
/// measured against the size it had last frame.
namespace {
/// A tooltip line with its |n breaks made real. FrameXML writes most of its
/// multi-line tooltips that way - the Wintergrasp timer's is three lines in
/// one string - and the markup parser only turns them into newlines as it
/// draws. Counted before that, the lines read as one row and ran out of the
/// bottom of the box. "||" is a literal bar and is left alone.
std::string withRealBreaks(const std::string& text) {
    if (text.find('|') == std::string::npos) return text;
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '|' && i + 1 < text.size()) {
            const char next = text[i + 1];
            if (next == '|') { out += "||"; ++i; continue; }
            if (next == 'n' || next == 'N') { out += '\n'; ++i; continue; }
        }
        out += text[i];
    }
    return out;
}
}  // namespace

/// The original's layout of a tooltip's current lines at `ppu` pixels per
/// unit. The sizing pass and the draw both ask, because FrameXML can add lines
/// between the two.
TooltipLayout WidgetRenderer::layoutTooltipLines(const Widget& w, float ppu) {
    std::vector<TooltipLineInput> in;
    in.reserve(w.tooltipLines.size());
    for (const auto& line : w.tooltipLines)
        in.push_back({withRealBreaks(line.left), withRealBreaks(line.right), line.wrap,
                      line.fontHeight, line.fontFace});
    return layoutTooltip(in, ppu, [](const std::string& face, int h) {
        return interfaceTextMeasure(face, h);
    });
}

void WidgetRenderer::resolveTooltipLineFonts(const Widget& w, const WidgetTree& tree, float ppu) {
    // A line past the ones the template declares takes the font of the last
    // declared one, as 2.4.3 makes it: ShoppingTooltip declares TextLeft1-4
    // (GameFontNormalSmall, GameFontNormal, GameFontHighlightSmall,
    // GameTooltipTextSmall) and native draws its lines 5 and on at 10, not
    // at GameTooltipText's 12.
    const Widget* lastDeclared = nullptr;
    for (size_t i = 0; i < w.tooltipLines.size(); ++i) {
        const auto* region = tree.findByName(w.name + "TextLeft" + std::to_string(i + 1));
        // A stand-in Frame made for anchoring has no font of its own.
        if (region && region->kind != WidgetKind::FontString) region = nullptr;
        if (region) lastDeclared = region;
        else region = lastDeclared;
        auto& line = w.tooltipLines[i];
        // TextLeft1 inherits GameTooltipHeaderText (14), the rest GameTooltipText (12).
        line.fontHeight = region ? interfaceFontSize(region->fontHeight, ppu) : (i == 0 ? 14.0f : 12.0f);
        line.fontFace = region ? region->fontFace : w.fontFace;
    }
}

void WidgetRenderer::sizeTooltipWidget(Widget* w, ImFont* font, WidgetTree& tree) {
    (void)font;
    if (w->tooltipLines.empty()) return;
    // Only something that really is a tooltip. The flag is set by whichever
    // widget a tooltip setter was called on, and a stray call sets it on a
    // frame that is not one - which then gets resized to fit lines it never
    // meant to show. The character sheet's model frame was 85x34 for that
    // reason: one line of text plus a tooltip's padding, in place of the
    // 233x215 its XML asks for.
    if (w->objectType != "GameTooltip") return;

    const float ppu = tree.uiScale() * (w->effScale > 0.0f ? w->effScale : 1.0f);
    resolveTooltipLineFonts(*w, tree, ppu);
    if (!interfaceNativeFace(w->tooltipLines.front().fontFace)) {
        // Nothing is drawn without the interface faces either; the first
        // frame after they are registered sizes it.
        return;
    }
    const TooltipLayout layout = layoutTooltipLines(*w, ppu);
    int rows = 0;
    for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
        w->tooltipLines[i].lines = static_cast<int>(layout.lines[i].rows.size());
        rows += w->tooltipLines[i].lines;
    }
    // The content width, in units; see Widget::tooltipWrapWidth.
    w->tooltipWrapWidth = layout.contentWidth / ppu;

    // The floor SetMinimumWidth asked for, applied to the finished width
    // rather than to the text box, because that is what FrameXML measures
    // against: it compares the money frame's width to GetMinimumWidth and
    // widens the tooltip to hold it.
    w->width  = std::max(layout.widthUnits(), w->tooltipMinWidth);
    w->height = layout.heightUnits();
    if (std::getenv("WOWEE_TOOLTIP_DIAG") != nullptr) {
        static double saidAt = 0.0;
        const double now = core::appTimeSeconds();
        if (now - saidAt > 0.4) {
            saidAt = now;
            LOG_WARNING("  sizeTooltip '", w->name, "': rows=", rows,
                        " -> height=", w->height, " width=", w->width,
                        " (content px=", layout.contentWidth, " ppu=", ppu,
                        " minW=", w->tooltipMinWidth, ")");
        }
    }

    // Put the per-line regions over the lines they stand for.
    //
    // GameTooltipTextLeft<n> is a real FontString - the template declares
    // the first two and anything past that is made on demand - and
    // FrameXML anchors to them by name: SetTooltipMoney hangs the coin
    // frame off TextLeft<NumLines()>. The text of a line lives in
    // tooltipLines here and is drawn from there, so those FontStrings hold
    // nothing, size to nothing, and the template's own chain chases that:
    // TextLeft2 sits at TextLeft1's BOTTOMLEFT less two units, and with
    // every height zero the whole column collapses into the top of the
    // tooltip two units apart. The flight cost was drawn across the
    // destination's name for exactly that reason.
    //
    // Their own anchors are replaced rather than their heights corrected,
    // so the boxes agree with the rows actually drawn instead of
    // accumulating the template's inter-line offset a second time.
    if (!w->name.empty()) {
        if (w->tooltipLineAnchors.size() < w->tooltipLines.size())
            w->tooltipLineAnchors.resize(w->tooltipLines.size(), 0);
        float top = kTooltipTextInset;
        for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
            const float advance = layout.lines[i].advanceUnits(ppu);
            const float rowH = advance - kTooltipLineGap;
            uint32_t& rid = w->tooltipLineAnchors[i];
            if (rid == 0) {
                const std::string ln = w->name + "TextLeft" + std::to_string(i + 1);
                if (const Widget* found = tree.findByName(ln)) rid = found->id;
            }
            if (rid != 0) {
                Anchor a;
                a.point = "TOPLEFT";
                a.relativeTo = w->id;
                a.relativePoint = "TOPLEFT";
                a.x = kTooltipTextInset;
                a.y = -top;
                tree.clearPoints(rid);
                tree.addPoint(rid, a);
                tree.setWidth(rid, std::max(layout.contentWidth / ppu, 1.0f));
                tree.setHeight(rid, rowH);
            }
            top += advance;
        }
    }
}

/// Every label and every texture that decides its own size, in one pass.
///
/// These were two passes, each walking all 28018 widgets to act on the few
/// thousand of its own kind. The work per widget is small and the walk is
/// not: a Widget is a large struct, so two scans of the array is twice the
/// memory traffic for the same answers. The two are independent - a label is
/// measured from its own text and a texture from its own image, the kinds are
/// disjoint, and neither writes to any widget but its own - so one scan
/// dispatching on kind gives the same result.
///
/// Tooltips are deliberately not in here; see sizeTooltipWidget.
///
/// Only the widgets that could measure differently than they did last pass:
/// those handed out for writing since (WidgetTree::TouchReader), and labels
/// whose rect or effective scale the layout changed. Sizing a widget twice
/// with nothing changed between is a no-op - a label keeps the text, face and
/// size it was measured with and returns when they match, and a texture is
/// sized once - so the rest of the tree, 22,000 widgets that nothing touched,
/// has nothing to gain from the visit. That visit was 1.3ms a frame.
///
/// Everything is sized when what the measurements depend on beyond the
/// widgets has changed: the interface scale, the registered faces, the
/// default font size, the asset manager.
///
/// WOWEE_WIDGET_VERIFY=1 then sizes every widget the old way and reports any
/// whose size that changed.
void WidgetRenderer::sizeArtAndText(WidgetTree& tree) {
    const auto sizeOne = [&](Widget* w) {
        if (!w) return;
        if (w->kind == WidgetKind::FontString) sizeFontStringWidget(w, tree.uiScale() * w->effScale);
        else if (w->kind == WidgetKind::Texture) sizeTextureWidget(w);
    };
    const SizingEnvironment now{
        .tree = &tree,
        .uiScale = tree.uiScale(),
        .fontGeneration = interfaceFontGeneration(),
        .defaultFontSize = ImGui::GetCurrentContext() != nullptr ? ImGui::GetFontSize() : 0.0f,
        .hasAssets = assets_ != nullptr,
    };
    const std::vector<uint32_t> touched = tree.takeTouched(WidgetTree::TouchReader::Sizing);
    if (now != sizedIn_) {
        sizedIn_ = now;
        for (size_t id = 1; id < tree.size(); ++id) sizeOne(tree.untracked(static_cast<uint32_t>(id)));
        core::noteFrameCount("widgets sized, summed over passes", tree.size());
    } else {
        for (uint32_t id : touched) sizeOne(tree.untracked(id));
        core::noteFrameCount("widgets sized, summed over passes", touched.size());
    }
    // Labels the sizing itself changed are noted by nobody: it writes through
    // untracked(). They need no second visit - see above.

    if (!widgetSweepVerifyEnabled()) return;
    uint64_t mismatches = 0;
    for (size_t id = 1; id < tree.size(); ++id) {
        Widget* w = tree.untracked(static_cast<uint32_t>(id));
        if (!w || w->kind == WidgetKind::Frame) continue;
        const float width = w->width, height = w->height, measuredSize = w->measuredSize;
        const bool autoSized = w->autoSized, wraps = w->wrapsToWidth;
        const std::string measuredText = w->measuredText, measuredFace = w->measuredFace,
                          measuredOutline = w->measuredOutline;
        sizeOne(w);
        if (width == w->width && height == w->height && measuredSize == w->measuredSize &&
            autoSized == w->autoSized && wraps == w->wrapsToWidth &&
            measuredText == w->measuredText && measuredFace == w->measuredFace &&
            measuredOutline == w->measuredOutline) {
            continue;
        }
        if (++mismatches <= 8) {
            LOG_ERROR("Widget verify: sizing skipped '", w->name, "' (id ", w->id, ", kind ",
                      static_cast<int>(w->kind), "): ", width, "x", height, " -> ",
                      w->width, "x", w->height, " text '", w->text, "'");
        }
    }
    core::noteFrameCount("widget verify: sizing mismatches", mismatches);
    core::noteFrameCount("widget verify: sizing checks", 1);
}



float WidgetRenderer::drawNativeRow(ImDrawList* dl, ImFont* font, const NativeTextMeasure& m,
                                    float x, float y, const std::vector<WrapRun>& runs,
                                    uint32_t fallback, float alpha, float pixelsPerUnit) {
    assert(font && m.face && m.pixelHeight > 0);
    const float size = static_cast<float>(m.pixelHeight);
    // The baseline is the face's own (ui/native_glyph_loader.hpp): glyphs
    // are drawn from the row's top.
    struct Glyph { uint32_t cp; size_t run; const char* b0; const char* b1; };
    std::vector<Glyph> glyphs;
    for (size_t r = 0; r < runs.size(); ++r) {
        if (!runs[r].texture.empty()) { glyphs.push_back({0, r, nullptr, nullptr}); continue; }
        const std::string& t = runs[r].text;
        size_t at = 0;
        while (at < t.size()) {
            const size_t b0 = at;
            const uint32_t cp = nextCodepoint(t, at);
            glyphs.push_back({cp, r, t.data() + b0, t.data() + at});
        }
    }
    for (size_t i = 0; i < glyphs.size(); ++i) {
        const Glyph& g = glyphs[i];
        const WrapRun& run = runs[g.run];
        if (g.cp == 0) {
            const float w = run.texWidth > 0.0f ? run.texWidth * pixelsPerUnit
                          : run.texHeight > 0.0f ? run.texHeight * pixelsPerUnit : size;
            const float h = run.texHeight > 0.0f ? run.texHeight * pixelsPerUnit : size;
            VkDescriptorSet tex = resident(run.texture);
            if (tex != kMissing) {
                const float top = y + (size - h) * 0.5f;
                dl->AddImage(reinterpret_cast<ImTextureID>(tex), ImVec2(x, top),
                             ImVec2(x + w, top + h), ImVec2(0, 0), ImVec2(1, 1),
                             IM_COL32(255, 255, 255, static_cast<int>(alpha * 255.0f)));
            }
            x += w;
            continue;
        }
        uint32_t col = fallback;
        if (run.hasColor) {
            float rgba[4] = {run.rgba[0], run.rgba[1], run.rgba[2], run.rgba[3]};
            col = packColor(rgba, alpha);
        }
        if (g.cp != ' ') dl->AddText(font, size, ImVec2(x, y), col, g.b0, g.b1);
        const uint32_t next = i + 1 < glyphs.size() ? glyphs[i + 1].cp : 0;
        x += static_cast<float>(m.pen(g.cp, next));
    }
    return x;
}

float WidgetRenderer::drawMarkupText(ImDrawList* dl, ImFont* font, float size, float pixelScale,
                                     ImVec2 at, uint32_t fallback, float alpha,
                                     const std::string& text, float wrapWidth,
                                     bool nonSpaceWrap, const char* justifyH,
                                     bool forceColor, WidgetTree* linkSink,
                                     uint32_t linkOwner, float gradientStart, float gradientLength,
                                     float continuationIndent, float lineHeightPx, float shadowPx,
                                     float boxWidth, int outlinePixels, bool allowPipeNewline,
                                     size_t maxLines, bool ellipsizeOverflow) {
    // Laid out by the original's rules (ui/native_text_metrics.hpp): the face
    // rasterized at a whole pixel height, glyphs on whole-pixel pens, lines
    // broken where 2.4.3 breaks them and one pixel height apart. ImGui's own
    // fractional advances drew every string about 7% narrower than native.
    const int pixelHeight = static_cast<int>(std::floor(size + 0.5f));
    if (pixelHeight <= 0 || text.empty()) return 0.0f;
    const NativeTextMeasure m = interfaceTextMeasure(font, pixelHeight, outlinePixels);
    assert(m.face && "interface text is drawn in a registered interface face");
    const float px = static_cast<float>(pixelHeight);
    const auto textureWidth = [&](const WrapRun& run) {
        return nativeTextureWidth(run, pixelHeight, pixelScale);
    };
    const auto lines = wrapTextNative(parseMarkup(text, allowPipeNewline), wrapWidth > 0.0f ? wrapWidth - shadowPx : 0.0f,
                                      nonSpaceWrap, m, textureWidth, continuationIndent,
                                      maxLines, ellipsizeOverflow);
    const float lineH = lineHeightPx > 0.0f ? lineHeightPx : px;
    // Glyphs are drawn from the row's top; the face's loader puts the
    // baseline where 2.4.3 does (ui/native_glyph_loader.hpp).
    float y = textOriginY(at.y);
    int characterIndex = 0;
    if (boxWidth < 0.0f) boxWidth = wrapWidth;
    const std::string justify = (boxWidth > 0.0f && justifyH) ? justifyH : "LEFT";
    for (size_t li = 0; li < lines.size(); ++li) {
        const NativeWrappedLine& line = lines[li];
        // Each line justifies inside the box on its own, which is what makes a
        // centred paragraph look centred rather than ragged from one offset.
        // Outlined strings inset their glyph pen by outlinePixels inside the
        // wider line box (measured on build 8606 across LEFT/CENTER/RIGHT).
        const float indent = li == 0 ? 0.0f : continuationIndent;
        float x = placeTextLine(at.x + indent, boxWidth - indent, line.width, shadowPx, justify)
                  + static_cast<float>(outlinePixels);
        // Every glyph of the line in order, so kerning reaches across runs.
        struct Glyph { uint32_t cp; size_t run; size_t b0, b1; };
        std::vector<Glyph> glyphs;
        for (size_t r = 0; r < line.runs.size(); ++r) {
            const std::string& t = line.runs[r].text;
            if (!line.runs[r].texture.empty()) { glyphs.push_back({0, r, 0, 0}); continue; }
            size_t pos = 0;
            while (pos < t.size()) {
                const size_t b0 = pos;
                const uint32_t cp = nextCodepoint(t, pos);
                glyphs.push_back({cp, r, b0, pos});
            }
        }
        size_t gi = 0;
        for (size_t r = 0; r < line.runs.size(); ++r) {
            const WrapRun& run = line.runs[r];
            const float runX = x;
            if (!run.texture.empty()) {
                const float w = textureWidth(run);
                const float h = run.texHeight > 0.0f ? run.texHeight * pixelScale : px;
                // Only on the pass that draws the text. The shadow and outline
                // passes repeat the same runs offset by a pixel, and an icon
                // drawn three times reads as a smear rather than as depth.
                if (!forceColor) {
                    VkDescriptorSet tex = resident(run.texture);
                    if (tex != kMissing) {
                        // Sat on the baseline like a capital, which is where
                        // the interface's own money frames put a coin.
                        const float top = y + (lineH - h) * 0.5f;
                        dl->AddImage(reinterpret_cast<ImTextureID>(tex),
                                     ImVec2(x, top), ImVec2(x + w, top + h),
                                     ImVec2(0, 0), ImVec2(1, 1),
                                     IM_COL32(255, 255, 255,
                                              static_cast<int>(alpha * 255.0f)));
                    }
                }
                x += w;
                ++gi;
                continue;
            }
            uint32_t col = fallback;
            // The shadow and outline passes draw the same glyphs in one colour;
            // a run's own colour would light them up.
            if (run.hasColor && !forceColor) {
                float rgba[4] = {run.rgba[0], run.rgba[1], run.rgba[2], run.rgba[3]};
                col = packColor(rgba, alpha);
            }
            for (; gi < glyphs.size() && glyphs[gi].run == r; ++gi) {
                const Glyph& g = glyphs[gi];
                const int firstVertex = dl->VtxBuffer.Size;
                if (g.cp != ' ') {
                    dl->AddText(font, px, ImVec2(x, y), col,
                                run.text.data() + g.b0, run.text.data() + g.b1);
                }
                if (gradientStart >= 0.0f) {
                    // Build 8606 (0x5c8810) subtracts floor(alpha / length)
                    // at each vertical glyph edge. Spaces advance the reveal too.
                    const int start = static_cast<int>(gradientStart);
                    const int length = static_cast<int>(gradientLength);
                    if (characterIndex >= start) {
                        for (int i = firstVertex; i < dl->VtxBuffer.Size; ++i) {
                            auto& vertex = dl->VtxBuffer[i];
                            const int corner = (i - firstVertex) % 4;
                            const int edge = 2 * (characterIndex - start) + ((corner == 1 || corner == 2) ? 1 : 0);
                            const int alphaByte = (vertex.col >> IM_COL32_A_SHIFT) & 255u;
                            const unsigned faded = length > 0 && characterIndex < start + length
                                ? static_cast<unsigned>(std::max(0, alphaByte - edge * (alphaByte / length))) : 0u;
                            vertex.col = (vertex.col & ~IM_COL32_A_MASK) | (faded << IM_COL32_A_SHIFT);
                        }
                    }
                }
                const uint32_t next = gi + 1 < glyphs.size() ? glyphs[gi + 1].cp : 0;
                x += static_cast<float>(m.pen(g.cp, next));
                ++characterIndex;
            }
            // Where the link landed, for the click that arrives in another
            // pass entirely. Only from the pass that draws the text itself -
            // the outline and shadow draw the same glyphs and would file the
            // same link two or three times over.
            if (linkSink && !forceColor && !run.link.empty()) {
                // Into the space the click arrives in, which is not the space
                // this draws in. dispatchMouse takes DisplaySize.y - MousePos.y
                // and divides by the interface scale, so the tree is in
                // interface units with y growing upward, while every
                // coordinate here is a screen pixel with y growing down.
                linkSink->addLinkRect(linkRectFromDraw(
                    linkOwner, run.link, run.text, runX, y, x - runX, lineH,
                    linkScreenH_, linkScale_, run.hyperlink));
            }
        }
        y += lineH;
    }
    return y - textOriginY(at.y);
}

void WidgetRenderer::drawSimpleHtml(ImDrawList* dl, WidgetTree& tree,
                                    const Widget& w, float ws,
                                    float x0, float y0, float x1) {
    ImFont* font = interfaceFaceOrDefault(w.fontFace);
    const float size = interfaceFontSize(w.fontHeight, ws) * ws;
    const float boxW = x1 - x0;
    const float wrapW = boxW > size ? boxW : 0.0f;
    float y = y0;
    for (const HtmlBlock& b : parseSimpleHtml(w.text)) {
        const std::string& align = b.align.empty() ? w.justifyH : b.align;
        if (b.kind == HtmlBlock::Kind::Image) {
            // The size the tag asked for, the picture's own where it asked
            // nothing, and the other side in proportion where it gave one.
            float iw = 0.0f, ih = 0.0f;
            textureSize(b.src, iw, ih);
            float dw = b.width, dh = b.height;
            if (dw <= 0.0f && dh <= 0.0f) { dw = iw; dh = ih; }
            else if (dw <= 0.0f) dw = ih > 0.0f ? dh * iw / ih : dh;
            else if (dh <= 0.0f) dh = iw > 0.0f ? dw * ih / iw : dw;
            dw *= ws;
            dh *= ws;
            if (dw <= 0.0f || dh <= 0.0f) {
                // Nothing to size it by: the tag gave no size and the file
                // could not be read. Said once, or it is just a gap.
                static std::set<std::string> saidPicture;
                if (saidPicture.insert(b.src).second) {
                    LOG_WARNING("SimpleHTML '", w.name.empty() ? "(unnamed)" : w.name,
                                "': picture '", b.src, "' does not resolve and "
                                "the tag gives no size, so it is left out");
                }
                continue;
            }
            // Never wider than the page, and narrowed in proportion so the
            // picture is smaller rather than squashed.
            if (boxW > 0.0f && dw > boxW) { dh *= boxW / dw; dw = boxW; }
            float ix = x0;
            if (align == "CENTER") ix = x0 + (boxW - dw) * 0.5f;
            else if (align == "RIGHT") ix = x1 - dw;
            VkDescriptorSet tex = resident(b.src);
            if (tex != kMissing) {
                dl->AddImage(reinterpret_cast<ImTextureID>(tex), ImVec2(ix, y),
                             ImVec2(ix + dw, y + dh), ImVec2(0, 0), ImVec2(1, 1),
                             IM_COL32(255, 255, 255,
                                      static_cast<int>(w.effAlpha * 255.0f)));
            }
            y += dh;
            continue;
        }
        if (w.hasShadow) {
            float sc[4] = {w.shadowColor[0], w.shadowColor[1],
                           w.shadowColor[2], w.shadowColor[3]};
            drawMarkupText(dl, font, size, ws,
                           ImVec2(x0 + std::round(w.shadowX * ws), y + std::round(-w.shadowY * ws)),
                           packColor(sc, w.effAlpha * w.shadowColor[3]), w.effAlpha,
                           b.text, wrapW, false, align.c_str(), true);
        }
        float h = drawMarkupText(dl, font, size, ws, ImVec2(x0, y),
                                 packColor(w.color, w.effAlpha), w.effAlpha, b.text,
                                 wrapW, false, align.c_str(), false, &tree, w.id);
        // A break at the end of a block finishes its last line rather than
        // opening another: "text<BR/></P>" is one line, and a lone <BR/>
        // between paragraphs is one blank line, not two.
        if (!b.text.empty() && b.text.back() == '\n') h -= std::floor(size + 0.5f);
        y += h;
    }
}

void WidgetRenderer::drawBackdrop(ImDrawList* dl, const Widget& w, float scale,
                                  float x0, float y0, float x1, float y1) {
    // Background sits inside the insets, which is what keeps it from showing
    // through the border drawn over it. The insets are interface units and the
    // rect is pixels, so they are scaled here - without it a tooltip's border
    // was half its proper thickness on a 1528-tall display and would be twice
    // it on a short one.
    const float bx0 = x0 + w.insetLeft * scale;
    const float by0 = y0 + w.insetTop * scale;
    const float bx1 = x1 - w.insetRight * scale;
    const float by1 = y1 - w.insetBottom * scale;
    if (bx1 > bx0 && by1 > by0) {
        VkDescriptorSet bg = resident(w.bgFile);
        const uint32_t col = packColor(w.backdropColor, w.effAlpha);
        if (bg != kMissing) {
            // Tiling repeats the art at its own size instead of stretching it,
            // which is the difference between a stone wall and a smear.
            float u1 = 1.0f, v1 = 1.0f;
            if (w.tileBackground && w.edgeSize > 0.0f) {
                // In units on both sides of the division, so the art repeats
                // at its authored size rather than at a rate that changes with
                // the window.
                u1 = (bx1 - bx0) / (w.edgeSize * scale);
                v1 = (by1 - by0) / (w.edgeSize * scale);
            }
            dl->AddImage(reinterpret_cast<ImTextureID>(bg), ImVec2(bx0, by0), ImVec2(bx1, by1),
                         ImVec2(0.0f, 0.0f), ImVec2(u1, v1), col);
        }
        // A backdrop with no background file has no background - only its edge.
        // Filling the rect instead painted every such frame in the backdrop
        // colour, which defaults to opaque white, and a wide one is a white
        // slab across the screen. Nothing is drawn here either while the art is
        // still being read.
    }

    VkDescriptorSet edge = resident(w.edgeFile);
    if (edge == kMissing || w.edgeSize <= 0.0f) return;

    // The edge file is eight square tiles in a row. Measured against the art
    // rather than assumed: UI-Tooltip-Border is 128x16 and UI-DialogBox-Border
    // 256x32, both exactly eight tiles wide.
    const float e = w.edgeSize * scale;
    const uint32_t col = packColor(w.borderColor, w.effAlpha);
    auto piece = [&](int index, float px0, float py0, float px1, float py1) {
        const float u0 = index / 8.0f, u1 = (index + 1) / 8.0f;
        dl->AddImage(reinterpret_cast<ImTextureID>(edge), ImVec2(px0, py0), ImVec2(px1, py1),
                     ImVec2(u0, 0.0f), ImVec2(u1, 1.0f), col);
    };
    // An edge is a run of square tiles, and the top and bottom ones are stored
    // on their side.
    //
    // Decoding UI-Tooltip-Border settles both points. It is 128x16 - eight
    // 16x16 tiles - and measuring each one's opacity by row and by column
    // gives: tiles 0 to 3 are all *vertical* lines, and 4 to 7 are the four
    // corners. There is no horizontal line anywhere in the file. Tiles 2 and 3
    // are the top and bottom edges kept rotated, which is why their lines sit
    // at opposite sides of the tile: rotated into place, one lands along the
    // top of its strip and the other along the bottom.
    //
    // Drawing them unrotated repeats a vertical line along a horizontal edge,
    // which is a row of tick marks across the top and bottom of every tooltip.
    // Stretching one instead - which is what this did before - smears that
    // line into a gradient, which is quieter but no more correct.
    //
    // Tiled by drawing repeated quads rather than by letting the UVs run past
    // 1: the eight tiles share one texture, so a u outside its own eighth
    // samples the neighbouring corner rather than repeating.
    auto run = [&](int index, float px0, float py0, float px1, float py1,
                   bool vertical) {
        const float span = vertical ? (py1 - py0) : (px1 - px0);
        if (span <= 0.0f) return;
        // Below a couple of pixels a tile carries no visible detail, and a
        // full-width frame would ask for a thousand quads to say nothing. One
        // tile stretched over the whole span is indistinguishable there and
        // bounded - and it goes through the same loop rather than a separate
        // path, so it keeps the rotation the horizontal edges need.
        // Bounded, because this is the one thing here whose cost grows with
        // the frame it is drawing. A border tiles at its authored size, so a
        // very wide frame would ask for a quad every sixteen pixels across -
        // fine for a tooltip, and hundreds for anything full-width. Past the
        // cap the remainder is stretched, which is what this did everywhere
        // before tiling and is indistinguishable at that length.
        constexpr float kMaxTiles = 64.0f;
        float step = (e < 2.0f) ? span : e;
        if (step > 0.0f && span / step > kMaxTiles) step = span / kMaxTiles;
        const float tu0 = index / 8.0f, tu1 = (index + 1) / 8.0f;
        // Counted rather than accumulated: adding step to a float each pass
        // drifts, and the last tile's length is derived from the position.
        // step is span when the edge inset is degenerate, so it can be zero
        // and the count has to tolerate that.
        const int tileCount = (step > 0.0f)
            ? static_cast<int>(std::ceil(span / step))
            : 0;
        for (int tile = 0; tile < tileCount; ++tile) {
            const float at = static_cast<float>(tile) * step;
            // The last tile is cut short rather than overhanging, and its UVs
            // are cut with it so the art is cropped rather than squeezed into
            // the remainder.
            const float len = std::min(step, span - at);
            const float frac = len / step;
            if (vertical) {
                dl->AddImage(reinterpret_cast<ImTextureID>(edge),
                             ImVec2(px0, py0 + at), ImVec2(px1, py0 + at + len),
                             ImVec2(tu0, 0.0f), ImVec2(tu1, frac), col);
            } else {
                // Quarter-turned: the strip runs along x, so screen x walks
                // the tile's v and screen y walks its u. That puts the tile's
                // left column along the top of the strip, which is where the
                // top edge's line lives - and the bottom edge's line, sitting
                // at the opposite side of its own tile, lands along the bottom
                // by the same mapping. One rotation serves both.
                const float ax0 = px0 + at, ax1 = px0 + at + len;
                dl->AddImageQuad(reinterpret_cast<ImTextureID>(edge),
                                 ImVec2(ax0, py0), ImVec2(ax1, py0),
                                 ImVec2(ax1, py1), ImVec2(ax0, py1),
                                 ImVec2(tu0, 0.0f),  ImVec2(tu0, frac),
                                 ImVec2(tu1, frac),  ImVec2(tu1, 0.0f), col);
            }
        }
    };
    // Edges first, then corners over them, so a corner is never clipped by the
    // run it meets.
    run(0, x0,     y0 + e, x0 + e, y1 - e, true);    // left
    run(1, x1 - e, y0 + e, x1,     y1 - e, true);    // right
    run(2, x0 + e, y0,     x1 - e, y0 + e, false);   // top
    run(3, x0 + e, y1 - e, x1 - e, y1,     false);   // bottom
    piece(4, x0,     y0,     x0 + e, y0 + e);   // top-left
    piece(5, x1 - e, y0,     x1,     y0 + e);   // top-right
    piece(6, x0,     y1 - e, x0 + e, y1);       // bottom-left
    piece(7, x1 - e, y1 - e, x1,     y1);       // bottom-right
}

void WidgetRenderer::drawStatusBar(ImDrawList* dl, const WidgetTree& tree, const Widget& w,
                                   float x0, float y0, float x1, float y1) {
    const float f = w.barFraction();
    if (f <= 0.0f) return;
    // Horizontal bars fill from the left; vertical ones from the bottom, which
    // in screen terms means growing upward from y1.
    const float fx1 = w.barVertical ? x1 : x0 + (x1 - x0) * f;
    const float fy0 = w.barVertical ? y1 - (y1 - y0) * f : y0;
    // The fill region's colour and gradient when the bar has one (2.4.3
    // keeps the fill as a texture region); the bar's own colour otherwise.
    const Widget* fill = w.barFillRegion ? tree.get(w.barFillRegion) : nullptr;
    std::array<ImU32, 4> col;
    if (fill) {
        col = cornerColors(*fill, w.effAlpha);
    } else {
        const ImU32 flat = packColor(w.barColor, w.effAlpha);
        col = {flat, flat, flat, flat};
    }
    const ImVec2 corners[4] = {ImVec2(x0, fy0), ImVec2(fx1, fy0), ImVec2(fx1, y1), ImVec2(x0, y1)};

    VkDescriptorSet tex = resident(w.barTexture);
    if (tex != kMissing) {
        // The texture is cropped to the filled part rather than squashed into
        // it, so a bar at half value shows half its art at its own scale.
        const float u1 = w.barVertical ? 1.0f : f;
        const float v0 = w.barVertical ? (1.0f - f) : 0.0f;
        const ImVec2 uvs[4] = {ImVec2(0.0f, v0), ImVec2(u1, v0), ImVec2(u1, 1.0f), ImVec2(0.0f, 1.0f)};
        addImageQuadColors(dl, reinterpret_cast<ImTextureID>(tex), corners, uvs, col);
    } else if (w.barTexture.empty()) {
        dl->AddRectFilledMultiColor(corners[0], corners[2], col[0], col[1], col[2], col[3]);
    }
}

void WidgetRenderer::drawColorPicker(ImDrawList* dl, const WidgetTree& tree,
                                     const Widget& w, const Widget& picker,
                                     float screenH,
                                     float x0, float y0, float x1, float y1) {
    const float* hsv = picker.pickerHSV;

    // Finds the wheel or the bar among the picker's children, which is how a
    // thumb learns the rect it has to sit on. The thumbs carry no anchors in
    // the XML at all - Blizzard's client moves them, and so does this.
    auto sibling = [&](Widget::ColorRole role) -> const Widget* {
        for (uint32_t id : picker.children) {
            const Widget* c = tree.peek(id);
            if (c && c->colorRole == role) return c;
        }
        return nullptr;
    };
    // A widget's rect in screen pixels, flipped the same way the draw loop
    // flips its own.
    const float s = tree.uiScale();
    auto rectOf = [&](const Widget& r, float& rx0, float& ry0,
                      float& rx1, float& ry1) {
        rx0 = r.left * s;
        rx1 = (r.left + r.rectW) * s;
        ry1 = screenH - r.bottom * s;
        ry0 = ry1 - r.rectH * s;
    };

    switch (w.colorRole) {
        case Widget::ColorRole::Wheel: {
            // Hue around, saturation outward, at full brightness.
            //
            // It was drawn at the brightness the bar is set to, on the reading
            // that the wheel should show the colour being chosen. The real
            // client's wheel is a fixed image and does not dim, and the reason
            // is what happens at the bottom of the bar: a colour picked on a
            // black one - a chat window's background is black - opens the wheel
            // at brightness nought, which painted the whole disc black. Every
            // hue was there and none of them could be seen, so the picker
            // looked broken and the only control that could bring it back was
            // the bar beside it.
            //
            // One fan of triangles with a colour per corner, rather than a
            // grid of flat cells.
            //
            // The cells were 48 sectors by 4 rings, each filled in its own
            // average colour, on the reading that 192 of them across a
            // 128-pixel disc is finer than the eye resolves. The colour was:
            // the seams were not. Every fill is antialiased, so each cell
            // faded out at its edge and its neighbour faded in against the
            // frame behind them both - a darker line down every sector and
            // round every ring, a wheel drawn in graph paper.
            //
            // A fan has no interior edges to seam: white in the middle, the
            // hues around the rim, and the saturation between them is the
            // rasteriser's own interpolation. It is also a quarter of the
            // geometry.
            constexpr int kSectors = 64;
            const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
            const float radius = std::min(x1 - x0, y1 - y0) * 0.5f;
            const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
            dl->PrimReserve(kSectors * 3, kSectors + 1);
            const unsigned int base = dl->_VtxCurrentIdx;
            // The middle, which is every hue at no saturation: white.
            dl->PrimWriteVtx(ImVec2(cx, cy), uv, IM_COL32_WHITE);
            for (int seg = 0; seg < kSectors; ++seg) {
                const float a = 6.2831853f * static_cast<float>(seg) / kSectors;
                const float rim[3] = {static_cast<float>(seg) / kSectors, 1.0f, 1.0f};
                float rgb[3];
                hsvToRgb(rim, rgb);
                // Screen y grows downward and the wheel's hue runs
                // anticlockwise, so the sine is negated to keep red at the
                // right and the order the same as the client's.
                dl->PrimWriteVtx(
                    ImVec2(cx + std::cos(a) * radius, cy - std::sin(a) * radius),
                    uv,
                    IM_COL32(int(rgb[0] * 255), int(rgb[1] * 255), int(rgb[2] * 255), 255));
            }
            for (int seg = 0; seg < kSectors; ++seg) {
                const unsigned int here = base + 1 + static_cast<unsigned int>(seg);
                const unsigned int next =
                    base + 1 + static_cast<unsigned int>((seg + 1) % kSectors);
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(base));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(here));
                dl->PrimWriteIdx(static_cast<ImDrawIdx>(next));
            }
            break;
        }
        case Widget::ColorRole::Value: {
            // Full brightness at the top down to black, in the hue and
            // saturation the wheel is showing.
            const float top[3] = {hsv[0], hsv[1], 1.0f};
            float rgb[3];
            hsvToRgb(top, rgb);
            const ImU32 hi = IM_COL32(int(rgb[0] * 255), int(rgb[1] * 255),
                                      int(rgb[2] * 255), 255);
            const ImU32 lo = IM_COL32(0, 0, 0, 255);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1),
                                        hi, hi, lo, lo);
            break;
        }
        case Widget::ColorRole::WheelThumb: {
            const Widget* wheel = sibling(Widget::ColorRole::Wheel);
            if (!wheel) break;
            float wx0, wy0, wx1, wy1;
            rectOf(*wheel, wx0, wy0, wx1, wy1);
            const float cx = (wx0 + wx1) * 0.5f, cy = (wy0 + wy1) * 0.5f;
            const float radius = std::min(wx1 - wx0, wy1 - wy0) * 0.5f;
            const float angle = hsv[0] * 6.2831853f;
            const float px = cx + std::cos(angle) * hsv[1] * radius;
            const float py = cy - std::sin(angle) * hsv[1] * radius;
            const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
            drawThumb(dl, w, px - hw, py - hh, px + hw, py + hh);
            break;
        }
        case Widget::ColorRole::ValueThumb: {
            const Widget* bar = sibling(Widget::ColorRole::Value);
            if (!bar) break;
            float bx0, by0, bx1, by1;
            rectOf(*bar, bx0, by0, bx1, by1);
            // Value one at the top of the bar, zero at the bottom.
            const float py = by0 + (1.0f - hsv[2]) * (by1 - by0);
            const float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
            const float cx = (bx0 + bx1) * 0.5f;
            drawThumb(dl, w, cx - hw, py - hh, cx + hw, py + hh);
            break;
        }
        case Widget::ColorRole::None:
            break;
    }
}

/// A picker thumb: its own art if the file is resident, and a plain outline
/// while it is not. The outline matters - the thumb is the only thing on the
/// wheel that says where the current colour is, and a picker that will not say
/// cannot be used at all.
void WidgetRenderer::drawThumb(ImDrawList* dl, const Widget& w,
                               float x0, float y0, float x1, float y1) {
    VkDescriptorSet tex = resident(w.texturePath);
    if (tex != VK_NULL_HANDLE && tex != kMissing) {
        dl->AddImage(reinterpret_cast<ImTextureID>(tex), ImVec2(x0, y0), ImVec2(x1, y1),
                     ImVec2(w.texCoord[0], w.texCoord[2]),
                     ImVec2(w.texCoord[1], w.texCoord[3]));
        return;
    }
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 255, 255, 230), 0.0f, 0, 2.0f);
    dl->AddRect(ImVec2(x0 - 1, y0 - 1), ImVec2(x1 + 1, y1 + 1), IM_COL32(0, 0, 0, 200));
}

void WidgetRenderer::drawSlider(ImDrawList* dl, const Widget& w,
                                float x0, float y0, float x1, float y1) {
    // A slider that declared a <ThumbTexture> has a real region for its grip,
    // and the layout now moves that region to the value. Painting a second one
    // here would double it - and worse, would ignore the region's own shown
    // state: ScrollFrame_OnScrollRangeChanged hides `<bar>ThumbTexture` when the
    // list fits, and a knob painted from the file path alone stayed on a bar
    // with nothing to scroll.
    if (w.thumbRegion != 0) return;

    VkDescriptorSet thumb = resident(w.thumbTexture);
    if (thumb == kMissing) return;

    // The thumb sits at the value along the track, and is as wide as the track
    // is narrow - a scroll bar's grip is square to its channel.
    const float f = w.barFraction();
    const uint32_t col = packColor(w.barColor, w.effAlpha);
    if (w.barVertical) {
        const float size = x1 - x0;
        // Screen y grows downward while a slider's value grows upward, so the
        // full value belongs at the top of the track.
        const float span = (y1 - y0) - size;
        const float top = y1 - size - f * span;
        dl->AddImage(reinterpret_cast<ImTextureID>(thumb), ImVec2(x0, top),
                     ImVec2(x1, top + size), ImVec2(0, 0), ImVec2(1, 1), col);
    } else {
        const float size = y1 - y0;
        const float span = (x1 - x0) - size;
        const float left = x0 + f * span;
        dl->AddImage(reinterpret_cast<ImTextureID>(thumb), ImVec2(left, y0),
                     ImVec2(left + size, y1), ImVec2(0, 0), ImVec2(1, 1), col);
    }
}

void WidgetRenderer::drawCooldown(ImDrawList* dl, const Widget& w,
                                  float x0, float y0, float x1, float y1) {
    if (w.cooldownDuration <= 0.0) return;
    const double elapsed = core::appTimeSeconds() - w.cooldownStart;
    if (elapsed < 0.0 || elapsed >= w.cooldownDuration) return;
    const float done = std::clamp(static_cast<float>(elapsed / w.cooldownDuration), 0.0f, 1.0f);
    const float effAlpha = std::clamp(w.effAlpha, 0.0f, 1.0f);
    if (effAlpha <= 0.0f) return;

    // -pi/2 is twelve o'clock and angles grow clockwise on a screen whose y
    // grows downward. In TBC 2.4.3 UI-Cooldown-Indicator.m2, the radial edge
    // always advances clockwise from twelve o'clock at angle (-pi/2 + 2*pi*done):
    //   - reverse == false (ability cooldown): dark wedge covers [edge, 3*pi/2],
    //     shrinking clockwise toward twelve o'clock as remaining time runs out.
    //   - reverse == true (aura timer): dark wedge covers [-pi/2, edge],
    //     growing clockwise from twelve o'clock as elapsed time advances.
    const ImVec2 centre((x0 + x1) * 0.5f, (y0 + y1) * 0.5f);
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float diag = std::sqrt(dx * dx + dy * dy);
    constexpr float kTwoPi = 6.2831853f;
    constexpr int kSegments = 48;
    const float sweepFraction = w.cooldownReverse ? done : (1.0f - done);
    const float startAngle = w.cooldownReverse
        ? (-kTwoPi * 0.25f)
        : (-kTwoPi * 0.25f + kTwoPi * done);
    const int shadeAlpha = static_cast<int>(153.0f * effAlpha + 0.5f);

    dl->PushClipRect(ImVec2(x0, y0), ImVec2(x1, y1), true);
    if (sweepFraction > 1.0e-4f && shadeAlpha > 0) {
        const int used = std::max(1, static_cast<int>(kSegments * sweepFraction));
        dl->PathClear();
        dl->PathLineTo(centre);
        for (int i = 0; i <= used; ++i) {
            const float a = startAngle + kTwoPi * sweepFraction * (static_cast<float>(i) / used);
            dl->PathLineTo(ImVec2(centre.x + std::cos(a) * diag,
                                  centre.y + std::sin(a) * diag));
        }
        dl->PathFillConvex(IM_COL32(0, 0, 0, shadeAlpha));
    }
    if (w.cooldownDrawEdge) {
        // Shipped Interface\Cooldown\edge.blp (16x16 RGBA) carries a golden
        // radial spoke along u~0.5 from v=0 (outer rim, RGBA 248,208,0,255) to
        // v=0.5 (icon centre), rotated clockwise by 2*pi*done over a half-diag
        // square so the spoke reaches the corners at 45 degrees.
        const float theta = kTwoPi * done;
        const float halfDiag = 0.5f * diag;
        const ImVec2 up(std::sin(theta) * halfDiag, -std::cos(theta) * halfDiag);
        const ImVec2 right(std::cos(theta) * halfDiag, std::sin(theta) * halfDiag);
        const VkDescriptorSet edgeTex = resident("Interface\\Cooldown\\edge.blp");
        if (edgeTex != VK_NULL_HANDLE && edgeTex != kMissing) {
            const ImVec2 p0(centre.x - right.x + up.x, centre.y - right.y + up.y);
            const ImVec2 p1(centre.x + right.x + up.x, centre.y + right.y + up.y);
            const ImVec2 p2(centre.x + right.x - up.x, centre.y + right.y - up.y);
            const ImVec2 p3(centre.x - right.x - up.x, centre.y - right.y - up.y);
            dl->AddImageQuad(reinterpret_cast<ImTextureID>(edgeTex),
                             p0, p1, p2, p3,
                             ImVec2(0.0f, 0.0f), ImVec2(1.0f, 0.0f),
                             ImVec2(1.0f, 1.0f), ImVec2(0.0f, 1.0f),
                             packColor(w.color, effAlpha));
        } else {
            dl->AddLine(centre,
                        ImVec2(centre.x + up.x, centre.y + up.y),
                        IM_COL32(248, 208, 0, static_cast<int>(220.0f * effAlpha + 0.5f)),
                        1.5f);
        }
    }
    dl->PopClipRect();
}

void WidgetRenderer::render(WidgetTree& tree, float screenW, float screenH) {
    layout(tree, screenW, screenH);
    draw(tree, screenW, screenH);
}

void WidgetRenderer::layout(WidgetTree& tree, float screenW, float screenH) {
    const auto suppressStart = std::chrono::steady_clock::now();
    linkScreenH_ = screenH;
    linkScale_ = tree.uiScale();
    // Every descriptor set in this cache belongs to the context, which frees
    // them all together. Drawing with one afterwards is a fault the GPU answers
    // by resetting, so the cache goes when they do - at the cost of re-uploading
    // whatever is on screen.
    if (vkCtx_) {
        const uint32_t generation = vkCtx_->uiTextureGeneration();
        if (generation != uiTextureGenerationSeen_) {
            uiTextureGenerationSeen_ = generation;
            if (!textures_.empty()) {
                LOG_WARNING("The UI textures were destroyed; dropping ",
                            textures_.size(),
                            " cached textures rather than drawing with the "
                            "descriptor sets that went with them");
                textures_.clear();
            }
        }
    }

    static const std::vector<std::string> kSuppressed = frameXmlSuppressedFrames();
    // Which of these never resolved, said once a few seconds in.
    //
    // A name that matches no frame suppresses nothing, silently - the window
    // it was meant to hide keeps opening beside this client's own, and the
    // list looks complete. Reported late rather than at load because several
    // of these frames belong to addons that are not loaded until something
    // asks for them, and a name is only wrong if it is still unresolved after
    // the interface has settled.
    static bool reportedUnresolved = false;
    static double firstSeen = 0.0;
    const double now = core::appTimeSeconds();
    if (firstSeen == 0.0) firstSeen = now;

    // Resolved once and kept, because findByName is a linear scan over every
    // widget with a string compare on each. Sixty-two names against several
    // thousand FrameXML widgets is a few hundred thousand comparisons a frame,
    // every frame, for a list that barely changes - the cost arrived with the
    // list, which grew from fifteen names to sixty-two in one sitting.
    //
    // The id is verified against the name before use, so a slot reused by a
    // different frame re-resolves rather than hiding the wrong one. Names that
    // do not resolve are retried on a timer, not per frame: several belong to
    // load-on-demand addons and only appear once something asks for them.
    static std::vector<uint32_t> resolved(kSuppressed.size(), 0);
    static double lastRetry = 0.0;
    const bool retryMisses = (now - lastRetry) > 1.0;
    if (retryMisses) lastRetry = now;

    for (size_t i = 0; i < kSuppressed.size(); ++i) {
        const std::string& name = kSuppressed[i];
        Widget* w = (resolved[i] != 0) ? tree.get(resolved[i]) : nullptr;
        if (w && w->name != name) w = nullptr;   // that slot is someone else now
        if (!w && (resolved[i] != 0 || retryMisses)) {
            w = tree.findByName(name);
            resolved[i] = w ? w->id : 0;
        }
        if (w) w->shown = false;
    }
    // Suppression is a drawing decision and nothing more. A frame hidden here
    // keeps every event it registered, and the frame dispatch does not filter
    // on visibility - rightly, because that is how the real client behaves and
    // FrameXML relies on it, registering and unregistering in OnShow/OnHide
    // where it wants otherwise.
    //
    // So a suppressed window is still running its handlers on every event this
    // client fires, and can still raise from one. Eighteen of them are live
    // this way. When judging whether a fault in some window can be reached, the
    // question is whether its events are fired, never whether it is on screen.
    //
    // What they do *not* run is OnShow and OnHide, and that is worth keeping
    // that way. LuaEngine::updateVisibility reports a change by comparing
    // `visible` against what it last reported, and the application calls it
    // after this render - so a frame that a handler showed earlier in the same
    // iteration is already false again by the time it looks, and never counts
    // as having appeared.
    //
    // That ordering is load-bearing rather than incidental. LootFrame_OnHide
    // calls CloseLoot(), which releases the loot on the server. Report
    // visibility before this runs and every suppressed loot window would show
    // for an instant, hide, and take the player's loot with it - through the
    // client's own loot window, which is the one actually on screen.

    if (!reportedUnresolved && (now - firstSeen) > 20.0) {
        reportedUnresolved = true;
        static const std::vector<std::string> kLazy = frameXmlLazySuppressedFrames();
        for (const std::string& name : kSuppressed) {
            // A frame from a load-on-demand addon is absent until that addon is
            // asked for, which is not a fault and must not read as one.
            if (std::find(kLazy.begin(), kLazy.end(), name) != kLazy.end()) continue;
            if (!tree.findByName(name)) {
                LOG_WARNING("FrameXML: nothing is named '", name,
                            "' - that suppression is doing nothing, and "
                            "whatever it was meant to hide is still shown");
            }
        }
    }

    // Timed one pass at a time, under WOWEE_FRAME_PROFILE.
    //
    // This function is 5ms of a 23ms frame - a fifth of it - and the stage
    // around it cannot see inside. Two guesses at which part were both wrong:
    // the offscreen character renders turned out to be 0.47ms between them,
    // and the two say-once diagnostics at the end turned out to be nothing at
    // all. So it is measured rather than reasoned about.
    //
    // The passes are also noted every frame as stages of the frame budget
    // report (core/frame_stage_times.hpp), with or without the flag.
    static const bool profile = core::envFlagEnabled("WOWEE_FRAME_PROFILE", false);
    tree.setTimeHiddenMarks(profile);
    core::noteFrameStage("addonWidgets/layout/suppressed frames",
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - suppressStart).count());
    struct PassTimes {
        double sizing = 0.0, solve = 0.0;
        int frames = 0;
        double reportedAt = 0.0;
    };
    static PassTimes times;
    const auto mark = [&](double& into, const char* stage, auto&& fn) {
        const auto t0 = std::chrono::steady_clock::now();
        fn();
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        into += ms;
        core::noteFrameStage(stage, ms);
    };

    // Labels and textures, in a single scan; see sizeArtAndText.
    //
    // Tooltips are not sized here any more. This pass runs before FrameXML's
    // OnUpdate handlers, and the micro button's tooltip is rebuilt by one of
    // them every frame, so sizing it here measured the lines it had last
    // frame and the draw then measured the lines it has now - two answers per
    // frame, and the tooltip flicked between the two widths they gave it.
    // WidgetRenderer::draw sizes them once, after FrameXML has finished.
    mark(times.sizing, "addonWidgets/layout/sizing", [&] { sizeArtAndText(tree); });

    mark(times.solve, "addonWidgets/layout/solve", [&] { tree.layout(screenW, screenH); });
    core::noteFrameStage("addonWidgets/layout/solve/anchor walk", tree.lastWalkMs());
    core::noteFrameStage("addonWidgets/layout/solve/draw order", tree.lastDrawOrderMs());
    if (profile) {
        core::noteFrameStage("addonWidgets/layout/solve/anchor walk/hidden frames",
                             tree.lastHiddenMarkMs());
    }
    core::noteFrameCount("layout passes", 1);
    core::noteFrameCount("layout passes with nothing moved", tree.lastPassWasClean() ? 1 : 0);
    core::noteFrameCount("bytes in one widget, summed over passes", sizeof(Widget));
    core::noteFrameCount("widgets in the tree, summed over passes", tree.size());
    core::noteFrameCount("widgets visible, summed over passes", tree.lastVisibleCount());
    core::noteFrameCount("widgets under hidden frames visited, summed over passes",
                         tree.lastHiddenMarkedCount());
    core::noteFrameCount("widgets handed out for writing, summed over passes",
                         tree.takeTouchCount());
    if (widgetSweepVerifyEnabled()) {
        for (const std::string& line : tree.verifyTracking()) {
            LOG_ERROR("Widget verify, after layout: ", line);
            core::noteFrameCount("widget verify: tracking faults after layout", 1);
        }
        core::noteFrameCount("widget verify: tracking faults after layout", 0);
    }

    if (profile) {
        ++times.frames;
        if (times.reportedAt == 0.0) times.reportedAt = now;
        if (now - times.reportedAt > 10.0 && times.frames > 0) {
            const double n = times.frames;
            LOG_WARNING("  WidgetRenderer::layout over ", times.frames,
                        " frames: sizing ", times.sizing / n,
                        "ms, anchor solve ", times.solve / n,
                        "ms/frame, over ", tree.size(), " widgets");
            LOG_WARNING("    of that solve: anchor walk ", tree.lastWalkMs(),
                        "ms, draw order ", tree.lastDrawOrderMs(),
                        "ms (last frame); ", tree.cleanPasses(), " of ",
                        tree.totalPasses(),
                        " passes had nothing to lay out; ", tree.lastVisibleCount(),
                        " of ", tree.size(), " widgets were visible");
            tree.resetPassCounts();
            times = PassTimes{};
            times.reportedAt = now;
        }
    }

    // The two below are diagnostics, and each says a given name once and
    // never again. Both walk every widget in the tree, and the first walks
    // each font string's parent chain on top of that, so between them they
    // were 4.98ms of a 21ms frame - a fifth of the frame spent, once the
    // interface had settled, confirming there was nothing to report.
    //
    // On a timer instead, the way the unresolved-suppression retry above is
    // and for the same reason. Text changes while the game runs, so they
    // cannot simply stop; a few times a second catches the same labels and
    // costs nothing measurable.
    static double lastReportScan = 0.0;
    if (now - lastReportScan > 1.0) {
        lastReportScan = now;
        reportOverflowingText(tree);
        reportLetteredAmounts(tree);
    }
}

/// Labels whose glyphs are wider than the rect they were given.
///
/// A font string with no width of its own is measured and the rect it gets is
/// that measurement, so the two agree by construction - unless the draw and the
/// measure disagree about the face or the size, and then the text runs out of
/// its own right edge. Where the label is anchored so that its right edge is
/// something else's left edge, that overspill lands on top of whatever is
/// there: the backpack's coin amounts are drawn over the coins that way.
///
/// Named nothing in particular so it catches whichever label it happens to be,
/// and each name is said once.
/// Labels holding a coin amount with a letter on the end of it.
///
/// "19g", "81s", "56c" - WoW writes the amount and the coin's picture, and the
/// only thing in the interface that writes the letter is the colourblind branch
/// of MoneyFrame_Update. Reported over three passes as letters beside the coins
/// in the backpack, and turning that branch off did not stop it, so whatever
/// writes them is somewhere else. This says which label holds one, by name.
void WidgetRenderer::reportLetteredAmounts(WidgetTree& tree) {
    for (size_t id = 1; id < tree.size(); ++id) {
        const Widget* w = tree.peek(static_cast<uint32_t>(id));
        if (!w || w->kind != WidgetKind::FontString || w->text.empty()) continue;
        // A run of digits with a single g, s or c after it and nothing else.
        const std::string& s = w->text;
        const char last = s.back();
        if (last != 'g' && last != 's' && last != 'c') continue;
        if (s.size() < 2) continue;
        bool digits = true;
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            if (s[i] < '0' || s[i] > '9') { digits = false; break; }
        }
        if (!digits) continue;

        static std::set<std::string> said;
        const std::string key = w->name.empty() ? std::string("(unnamed)") : w->name;
        if (!said.insert(key).second) continue;
        LOG_WARNING("Coin amount written with a letter: ", key, " holds \"", s,
                    "\" - WoW writes the amount and the coin's picture, and only "
                    "MoneyFrame_Update's colourblind branch writes the letter. "
                    "ENABLE_COLORBLIND_MODE is \"", "0", "\" here, so this came "
                    "from somewhere else");
    }
}

void WidgetRenderer::reportOverflowingText(WidgetTree& tree) {
    for (size_t id = 1; id < tree.size(); ++id) {
        const Widget* w = tree.peek(static_cast<uint32_t>(id));
        if (!w || w->kind != WidgetKind::FontString) continue;
        if (!w->autoSized || w->text.empty() || w->rectW <= 0.0f) continue;
        // On screen only. A hidden label's rect is whatever it was last solved
        // to, and the full pass does not solve hidden frames - so one measured
        // on demand while its page was still being built keeps that answer.
        // The retired voice chat page was reported at every login this way:
        // its message was measured inside a one-unit frame during OnLoad, the
        // frame was then sized to the text, and the page was never shown to
        // lay out again.
        if (!w->visible) continue;

        // Against the width this label was measured to need, not against a
        // fresh measurement: a label stretched between two anchors is given
        // their span and is legitimately narrower than its text, which is
        // ordinary clipping and not what this is for. What is worth saying is
        // a label that asked for a width, was measured, and then got a rect
        // narrower than the answer.
        //
        // A pixel of slack, because rounding between the two is not a fault.
        // Through the scale its chain is drawn at: the rect is in scaled units
        // and the measurement is not, so a frame that has been scaled down -
        // every boss frame is - would otherwise read as an overflow when it is
        // simply smaller.
        float chainScale = 1.0f;
        for (uint32_t up = static_cast<uint32_t>(id), guard = 0;
             up != 0 && guard <= tree.size(); ++guard) {
            const Widget* node = tree.peek(up);
            if (!node) break;
            chainScale *= node->scale;
            up = node->parent;
        }
        const float drawn = w->width * chainScale;
        if (w->width <= 0.0f || w->rectW >= drawn - 1.0f) continue;

        static std::set<std::string> said;
        const std::string key = w->name.empty() ? std::string("(unnamed)") : w->name;
        if (!said.insert(key).second) continue;
        LOG_WARNING("Text wider than its rect: ", key, " \"", w->text,
                    "\" draws ", drawn, " into ", w->rectW,
                    " - fontHeight=", w->fontHeight,
                    " size=", interfaceFontSize(w->fontHeight),
                    " face=", w->fontFace.empty() ? "(default)" : w->fontFace.c_str(),
                    " currentFontSize=", ImGui::GetFontSize(),
                    " scale=", tree.uiScale(),
                    " - whatever its right edge is anchored to is being drawn over");
    }
}

// What is on screen, and what should be but is not.
//
// None of this draws anything. It is the instrumentation the FrameXML
// transition is being carried out with: a list of every drawn widget with its
// rect and its text, so a stray label can be traced back to the frame that put
// it there; a check that the elements handed over actually arrived; and a
// report of frames FrameXML is drawing that no element accounts for.
//
// Split out of draw() because it was 536 of its 1193 lines - a function named
// draw that spent nearly half its length not drawing.
namespace {

/// WOWEE_WIDGET_DUMP - how much this renderer says about what it drew.
///
/// 1 lists what is drawn; 2 lists every named widget whether drawn or not,
/// which is what shows a container's own rect - a frame paints nothing itself,
/// so the thing that mispositioned everything under it never appears in a list
/// of what was painted. 3 and 4 outline widgets in place, and 5 draws ImGui's
/// own font atlas as a control.
///
/// Read once. It was a static local of draw(), which is where the reporting
/// used to live too; the reporting moved out and the drawing still needs it.
int widgetDumpLevel() {
    static const int level = [] {
        const char* v = std::getenv("WOWEE_WIDGET_DUMP");
        if (!v || !*v) return 0;
        return std::atoi(v);
    }();
    return level;
}

}  // namespace

void WidgetRenderer::reportWidgetDiagnostics(WidgetTree& tree,
                                             const std::vector<const Widget*>& order,
                                             float s, float screenW, float screenH) {
    // What is actually on screen, named, once, when asked for.
    //
    // A stray label is very hard to identify from a screenshot: the text says
    // what it says, and nothing says which frame put it there. This lists every
    // drawn widget with its name, its rect and its text, which turns "what is
    // that in the middle of the screen" into one line of log.
    // 1 lists what is drawn; 2 lists every named widget whether drawn or not,
    // which is what shows a container's own rect - a frame paints nothing
    // itself, so the thing that mispositioned everything under it never
    // appears in a list of what was painted.
    // Not on the first frame. Textures upload a few per frame, so a dump taken
    // immediately reports nothing resident and says only that the load had not
    // finished - which is true and useless. A couple of seconds in, what is
    // missing is missing for a reason.
    static int framesSeen = 0;
    static bool dumped = false;
    ++framesSeen;

    // Did the elements handed over actually arrive?
    //
    // Reported without being asked for, because the alternative is reading a
    // screenshot for whether a frame is present, hidden, or laid out to
    // nothing - three failures that look identical from outside and quite
    // different here. Late enough that textures have had time to upload.
    //
    // Twice: once when the interface has finished loading, and again once the
    // player is in the world. Those are two different pictures, because
    // FrameXML repositions and hides frames from PLAYER_ENTERING_WORLD - at
    // load every frame is still where its XML put it. Reading a load-time
    // report as though it described the running game cost several rounds of
    // chasing a durability frame that had already been moved by the time
    // anyone could see it.
    static int passesDone = 0;
    static int worldFrame = 0;
    if (worldFrame == 0 && frameXmlWorldEntered()) worldFrame = framesSeen;
    const bool loadPass  = (passesDone == 0 && framesSeen > 120);
    // Well after world entry, not just after it: FrameXML is loaded at world
    // entry rather than at startup, so a second pass a hundred frames later
    // lands in the same moment as the first and reports the same picture.
    const bool worldPass = (passesDone == 1 && worldFrame != 0 &&
                            framesSeen > worldFrame + 600);
    // The first time the character sheet is open, ask for a report of its own
    // accord. Its labels only exist to be looked at while it is up, and no
    // automatic checkpoint ever coincides with that.
    static bool sawCharacterSheet = false;
    if (!sawCharacterSheet) {
        if (const Widget* sheet = tree.findByName("CharacterFrame");
            sheet && sheet->visible) {
            sawCharacterSheet = true;
            frameXmlRequestCheck();
        }
    }

    // Frames FrameXML puts on screen that no element accounts for.
    //
    // Every frame around it, and this runs every frame rather than on the
    // checkpoints below, because the ones worth catching are the ones that are
    // only up for a moment: the zone banner fades in on a crossing and was
    // drawn beside this client's own for months without any check mentioning
    // it. A checkpoint pass would have to land inside the fade to see it.
    //
    // frameXmlReportUnaccountedElements cannot find these. It iterates the
    // element list, so it reports gaps among names somebody already thought of,
    // and zone text was not an element at all. This asks the question from the
    // other end - what is on screen - which is the end that needs no foresight.
    //
    // Said once per name, ever. A frame that is legitimately unlisted costs one
    // line for the life of the process.
    {
        static const std::set<std::string> accounted = [] {
            const auto all = frameXmlAccountedFrames();
            return std::set<std::string>(all.begin(), all.end());
        }();
        static std::set<std::string> said;
        // UIParent's own children only: every panel hangs off it, and the parts
        // inside a panel are that panel's business rather than the takeover's.
        //
        // The id is cached because findByName scans the tree backwards and
        // UIParent is built early, so looking it up by name every frame walks
        // almost the whole tree - a cost worth paying nowhere, least of all for
        // a diagnostic. Re-resolved if it ever stops naming UIParent, which is
        // what a rebuilt tree would look like from here.
        static uint32_t rootId = 0;
        const Widget* root = rootId ? tree.peek(rootId) : nullptr;
        if (!root || root->name != "UIParent") {
            root = tree.findByName("UIParent");
            rootId = root ? root->id : 0;
        }
        if (root) {
            for (const uint32_t childId : root->children) {
                const Widget* w = tree.peek(childId);
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                if (accounted.count(w->name) || said.count(w->name)) continue;
                said.insert(w->name);
                LOG_WARNING("FrameXML: '", w->name, "' is on screen and no "
                            "element accounts for it - if this client draws the "
                            "same thing, both are up");
            }
        }
    }

    const bool askedFor = frameXmlTakeCheckRequest();
    if (loadPass || worldPass || askedFor) {
        if (!askedFor) ++passesDone;
        const char* when = askedFor ? "on request" : (loadPass ? "at load" : "in world");

        // Before reporting anything, give back any element whose top-level
        // frame does not exist. Handing one over hides this client's own, so a
        // panel that did not build is not a worse panel - it is no panel, with
        // no way back to the one that worked. Only in world: at load a panel
        // that builds on demand has not been asked for yet.
        if (worldPass || askedFor) {
            const int given = frameXmlReleaseUnbuiltElements(
                [&tree](const std::string& name) { return tree.findByName(name) != nullptr; });
            if (given > 0) {
                LOG_WARNING("FrameXML: ", given, " element(s) handed back; this "
                            "client draws them for the rest of the session");
            }
        }

        // The whole report at warning when somebody typed /fxcheck, and at
        // debug when it runs by itself at load and on entering the world: two
        // screens of frame states on every session, in a log whose warnings are
        // meant to be the things worth reading. WOWEE_LOG_LEVEL=debug brings the
        // automatic ones back.
        const core::LogLevel checkLevel =
            askedFor ? core::LogLevel::WARNING : core::LogLevel::DEBUG;
        auto report = [checkLevel](auto&&... parts) {
            core::Logger::getInstance().at(checkLevel,
                                           std::forward<decltype(parts)>(parts)...);
        };
        const std::vector<std::string> wanted = frameXmlCheckFrames();
        if (!wanted.empty()) {
            report("FrameXML takeover check ", when, ", on ", screenW, "x", screenH,
                        " px (scale ", s, "):");
            // Anything that landed off the screen, whoever it belongs to.
            //
            // A frame in the wrong place is only findable by name if you can
            // guess the name, and the thing that looks wrong on screen is
            // rarely the thing you would have thought to check. Position is
            // the question actually being asked, so ask it of everything.
            int offscreen = 0;
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.peek(static_cast<uint32_t>(id));
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                const float l = w->left * s, b = w->bottom * s;
                const float r = (w->left + w->rectW) * s;
                const float t = (w->bottom + w->rectH) * s;
                if (l < screenW && r > 0.0f && b < screenH && t > 0.0f) continue;
                if (++offscreen > 12) break;
                report("  OFF SCREEN ", w->name, " rect=(", w->left, ",",
                            w->bottom, " ", w->rectW, "x", w->rectH, ")");
            }
            if (offscreen > 12) report("  ... and more");

            // Shown, and no size to be shown at.
            //
            // The off-screen scan above skips these deliberately - a rect of
            // zero is not off screen - so a frame that is laid out, told to
            // draw, and occupies nothing has been the one shape this check
            // could not see. It is a real signature rather than a curiosity:
            // uidropdownmenu asks for "uiscale", an exact-match CVar read
            // answered "0" for it, and every dropdown in the interface opened
            // at SetScale(0) - built, shown, and drawing nothing. Anything
            // that multiplies into a size can do that.
            //
            // Only where a size was ASKED FOR and did not survive. A frame
            // declared with no size of its own is sized by its anchors or not
            // at all, and plenty are deliberately sizeless - reporting those
            // would print a page every run, which trains the reader to skip
            // the whole check, the way the three shared UIParents would have.
            //
            // Declared non-zero and resolved to zero is unambiguous. The rect
            // carries the effective scale, so a zero anywhere up the scale
            // chain lands here and nowhere else.
            {
                int flat = 0;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->name.empty()) continue;
                    if (w->width <= 0.0f && w->height <= 0.0f) continue;
                    if (w->rectW > 0.0f && w->rectH > 0.0f) continue;
                    if (++flat > 10) break;
                    report("  NO SIZE ", w->name, " asks for ", w->width,
                                "x", w->height, " and resolves to ", w->rectW,
                                "x", w->rectH, " (scale ", w->effScale, ")");
                }
                if (flat > 10) report("  ... and more");
            }

            // Visible, named, and anchored to nothing.
            //
            // An unanchored frame falls to the centre of its parent, so this
            // is what a stray panel in the middle of the screen actually is -
            // and the shape is unmistakable once looked for, where hunting it
            // by name means guessing what it is from a screenshot.
            // Names carried by more than one visible widget.
            //
            // Only the last one to take a name can be found by it, so a
            // duplicate is invisible to every lookup while both are still
            // drawn - which reads as one label rendered twice in two places.
            {
                std::map<std::string, int> seen;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->name.empty()) continue;
                    ++seen[w->name];
                }
                int dupes = 0;
                for (const auto& [name, count] : seen) {
                    if (count < 2) continue;
                    // UIParent and WorldFrame are meant to be shared. The tree
                    // has a root of that name, the bootstrap builds a
                    // full-size one so FrameXML's own has something to fill,
                    // and FrameXML then declares it as well. Reporting the
                    // three every run trains the reader to skip the line, and
                    // the line's whole value is catching the duplicate nobody
                    // intended.
                    if (name == "UIParent" || name == "WorldFrame") continue;
                    if (++dupes > 10) break;
                    report("  DUPLICATE ", name, " - ", count,
                                " visible widgets share this name");
                }
            }

            // Two labels showing the same words.
            //
            // A duplicate that shares no name is invisible to the scan above,
            // and the interface draws plenty of labels without one - so the
            // text itself is what identifies the pair.
            {
                std::map<std::string, int> texts;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.size() < 3) continue;   // too short to mean anything
                    ++texts[w->text];
                }
                int pairs = 0;
                for (size_t id = 1; id < tree.size() && pairs < 8; ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.size() < 3 || texts[w->text] < 2) continue;
                    ++pairs;
                    report("  SAME TEXT \"", w->text, "\" on ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " rect=(", w->left, ",", w->bottom, " ",
                                w->rectW, "x", w->rectH, ")");
                }
            }

            // Two visible labels sitting on top of each other.
            //
            // Catches a pair the text scan cannot: one still showing its XML
            // placeholder while the other has the real value reads as two
            // different strings, and by name they may share nothing at all.
            {
                std::vector<const Widget*> labels;
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.empty() || w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                    labels.push_back(w);
                }
                int overlaps = 0;
                for (size_t i = 0; i < labels.size() && overlaps < 8; ++i) {
                    for (size_t j = i + 1; j < labels.size() && overlaps < 8; ++j) {
                        const Widget* a = labels[i];
                        const Widget* b = labels[j];
                        const float ox = std::min(a->left + a->rectW, b->left + b->rectW) -
                                         std::max(a->left, b->left);
                        const float oy = std::min(a->bottom + a->rectH, b->bottom + b->rectH) -
                                         std::max(a->bottom, b->bottom);
                        if (ox <= 0.0f || oy <= 0.0f) continue;
                        // Meaningfully on top of each other, not merely touching:
                        // stacked bar labels share an edge by a unit or two and
                        // are not what this is looking for.
                        const float smaller = std::min(a->rectW * a->rectH,
                                                       b->rectW * b->rectH);
                        if (smaller <= 0.0f || (ox * oy) < smaller * 0.5f) continue;
                        ++overlaps;
                        report("  OVERLAPPING LABELS ",
                                    a->name.empty() ? "(unnamed)" : a->name.c_str(),
                                    " \"", a->text, "\" over ",
                                    b->name.empty() ? "(unnamed)" : b->name.c_str(),
                                    " \"", b->text, "\" at (", a->left, ",", a->bottom, ")");
                    }
                }
            }

            // Anything at all sitting over the paperdoll's rotate arrows.
            //
            // Text is drawn there and the label scan below does not see it, so
            // it is not a FontString - an edit box draws its own text and a
            // tooltip draws its lines, and neither is one.
            if (const Widget* arrow = tree.findByName("CharacterModelFrameRotateLeftButton");
                arrow && arrow->visible) {
                for (size_t id = 1; id < tree.size(); ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->id == arrow->id) continue;
                    if (w->left > arrow->left + arrow->rectW + 60.0f) continue;
                    if (w->left + w->rectW < arrow->left - 20.0f) continue;
                    if (w->bottom > arrow->bottom + arrow->rectH) continue;
                    if (w->bottom + w->rectH < arrow->bottom) continue;
                    const bool hasWords = !w->text.empty() || !w->editText.empty() ||
                                          !w->tooltipLines.empty();
                    if (!hasWords) continue;
                    report("  OVER THE ARROWS ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " kind=", static_cast<int>(w->kind),
                                " text=\"", w->text, "\" edit=\"", w->editText,
                                "\" lines=", w->tooltipLines.size(),
                                " rect=(", w->left, ",", w->bottom, " ",
                                w->rectW, "x", w->rectH, ")");
                }
            }

            // Every label inside the character sheet while it is open.
            //
            // Something is drawn over its rotate arrows and it is not a second
            // copy of the name - the same-text and overlap scans both rule that
            // out - so the way to find it is to list what is in there.
            if (const Widget* sheet = tree.findByName("CharacterFrame");
                sheet && sheet->visible) {
                int listed = 0;
                for (size_t id = 1; id < tree.size() && listed < 24; ++id) {
                    const Widget* w = tree.peek(static_cast<uint32_t>(id));
                    if (!w || !w->visible || w->kind != WidgetKind::FontString) continue;
                    if (w->text.empty()) continue;
                    if (w->left < sheet->left || w->bottom < sheet->bottom) continue;
                    if (w->left > sheet->left + sheet->rectW) continue;
                    if (w->bottom > sheet->bottom + sheet->rectH) continue;
                    ++listed;
                    report("  SHEET LABEL ",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                " \"", w->text, "\" rect=(", w->left, ",", w->bottom,
                                " ", w->rectW, "x", w->rectH, ")");
                }
                // The tabs themselves, with the state that decides whether a
                // click reaches them. WoW disables the tab you are already on,
                // so exactly one being disabled is right and all of them being
                // disabled is the fault - and the label dump above cannot tell
                // those two apart.
                for (int i = 1; i <= 5; ++i) {
                    const std::string tabName = "CharacterFrameTab" + std::to_string(i);
                    const Widget* tab = tree.findByName(tabName);
                    if (!tab) {
                        report("  SHEET TAB ", tabName, " NOT BUILT");
                        continue;
                    }
                    report("  SHEET TAB ", tabName,
                                tab->shown ? " shown" : " HIDDEN",
                                tab->enabled ? " enabled" : " DISABLED",
                                " rect=(", tab->left, ",", tab->bottom,
                                " ", tab->rectW, "x", tab->rectH, ")");
                }
            }

            int orphans = 0;
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.peek(static_cast<uint32_t>(id));
                if (!w || !w->visible || w->name.empty()) continue;
                if (w->kind != WidgetKind::Frame) continue;
                if (!w->anchors.empty()) continue;
                if (w->rectW <= 0.0f || w->rectH <= 0.0f) continue;
                if (w->parent == tree.rootId()) {
                    // The root's own children legitimately fill it.
                    if (w->rectW >= screenW / s - 1.0f) continue;
                }
                if (++orphans > 10) break;
                report("  UNANCHORED ", w->name, " rect=(", w->left, ",",
                            w->bottom, " ", w->rectW, "x", w->rectH, ")");
            }
            if (orphans > 10) report("  ... and more");

            // The next elements, so readiness can be judged before the
            // client's own version is hidden and there is no way back within
            // the run.
            std::vector<std::string> all = wanted;
            const std::vector<std::string> candidates = frameXmlCandidateFrames();
            const size_t firstCandidate = all.size();
            all.insert(all.end(), candidates.begin(), candidates.end());

            size_t index = 0;
            int quiet = 0;
            for (const std::string& entry : all) {
                const bool candidate = (index++ >= firstCandidate);
                if (askedFor && candidate && index == firstCandidate + 1) {
                    report("  -- not handed over yet, for readiness --");
                }
                // "TargetFramePortrait|TargetPortrait": one region that each
                // interface names its own way. The first that exists is the
                // one reported; none existing is reported under all names.
                std::string name = entry;
                const Widget* w = nullptr;
                for (size_t at = 0; at <= entry.size();) {
                    const size_t bar = std::min(entry.find('|', at), entry.size());
                    if (const Widget* found = tree.findByName(entry.substr(at, bar - at))) {
                        w = found;
                        name = entry.substr(at, bar - at);
                        break;
                    }
                    at = bar + 1;
                }
                if (!w) {
                    // Distinguished so the line does not read as a failure: an
                    // aura button that does not exist yet is the normal state
                    // for a character carrying no auras - and on an automatic
                    // pass it is not worth a line at all.
                    if (frameXmlBuiltOnDemand(name)) {
                        if (askedFor) {
                            report("  ", name, " - not built yet (created when needed)");
                        }
                    } else {
                        report("  ", name, " - NOT BUILT");
                    }
                    continue;
                }
                const bool offscreen = (w->left * s > screenW) ||
                                       (w->bottom * s > screenH) ||
                                       ((w->left + w->rectW) * s < 0.0f) ||
                                       ((w->bottom + w->rectH) * s < 0.0f);
                // A status bar's numbers, because an empty bar and a bar
                // that was never given a value look identical, and the second
                // is the one that has been happening.
                std::string bar;
                if (w->isStatusBar) {
                    bar = " value=" + std::to_string(w->barValue) +
                          " of [" + std::to_string(w->barMin) + "," +
                          std::to_string(w->barMax) + "]" +
                          (w->barTexture.empty()
                               ? std::string(" NOBARTEXTURE")
                               : (w->visible && resident(w->barTexture) == kMissing
                                      ? " BARTEXNOTRESIDENT" : ""));
                }
                // Whether it can be clicked at all, which is a different
                // question from whether it is in the right place - a button
                // that takes no mouse looks identical to one whose handler
                // does nothing.
                const char* mouse = w->mouseEnabled ? " takesMouse" : "";
                // What a label actually says. A font string that is built,
                // shown and empty looks identical from every other field here,
                // and empty is the interesting case - a level with no number
                // in it is a frame that was never told the number.
                // Which slice of its atlas a texture is showing. A stack of
                // pieces cut from one file is only debuggable with these: the
                // rects can all look plausible while the slices are wrong.
                std::string slice;
                if (w->kind == WidgetKind::Texture &&
                    (w->texCoord[0] != 0.0f || w->texCoord[1] != 1.0f ||
                     w->texCoord[2] != 0.0f || w->texCoord[3] != 1.0f)) {
                    slice = " texcoord=[" + std::to_string(w->texCoord[0]) + "," +
                            std::to_string(w->texCoord[1]) + "," +
                            std::to_string(w->texCoord[2]) + "," +
                            std::to_string(w->texCoord[3]) + "]";
                }
                const std::string label =
                    (w->kind == WidgetKind::FontString)
                        ? (w->text.empty() ? std::string(" text=(empty)")
                                           : " text=\"" + w->text + "\"")
                        : std::string();
                // Where it sits in the stack, which is what decides a click
                // between a frame and the frame on top of it.
                // What kind of thing answered to the name, and how many anchors
                // it has. A frame reported at the size of a piece of text is
                // either a mislabelled region or a frame something resized, and
                // those need opposite fixes.
                const char* kindName =
                    (w->kind == WidgetKind::Texture)    ? " kind=texture"
                  : (w->kind == WidgetKind::FontString) ? " kind=label"
                                                        : "";
                const std::string anchors =
                    " anchors=" + std::to_string(w->anchors.size());
                const std::string stack =
                    " strata=" + std::to_string(static_cast<int>(w->effStrata)) +
                    " level=" + std::to_string(w->effLevel);
                // The roll call is for the asked-for check. Firing it at load
                // and again in world put four hundred and thirty nine lines
                // into a twenty-three second log, nearly half of everything
                // written, and a reader who scrolls past a page of frames that
                // are fine scrolls past the one that is not. The automatic
                // passes keep only the rows that say something is wrong; the
                // scans above them - off screen, no size, duplicate, same
                // text, overlapping - report unconditionally either way.
                const bool troubled =
                    bar.find("NOBARTEXTURE") != std::string::npos ||
                    bar.find("BARTEXNOTRESIDENT") != std::string::npos ||
                    w->rectW <= 0.0f || w->rectH <= 0.0f || offscreen ||
                    (w->visible && w->kind == WidgetKind::Texture &&
                     w->externalTexture == 0 && !w->texturePath.empty() &&
                     resident(w->texturePath, w->blendAdd, w->desaturated) == kMissing);
                if (!askedFor && !troubled) { ++quiet; continue; }
                report("  ", name,
                            (w->visible ? " shown" : " HIDDEN"), mouse, kindName, anchors,
                            stack, bar, label, slice,
                            (w->rectW <= 0.0f || w->rectH <= 0.0f ? " NOSIZE" : ""),
                            (offscreen ? " OFFSCREEN" : ""),
                            " rect=(", w->left, ",", w->bottom, " ",
                            w->rectW, "x", w->rectH, ")",
                            // An external texture is what is actually drawn,
                            // and the path beside it is only the fallback the
                            // interface set - so the report has to say which
                            // of the two is on screen.
                            (w->externalTexture != 0 ? " LIVE" : ""),
                            // Only worth saying of something being drawn.
                            // Textures upload when first drawn, so anything
                            // hidden reports missing art whether or not the
                            // file exists - which reads as a fault and is not
                            // one. Twice now that has sent someone looking for
                            // a .blp that was on disk all along.
                            (w->visible && w->kind == WidgetKind::Texture &&
                             w->externalTexture == 0 && !w->texturePath.empty() &&
                             resident(w->texturePath, w->blendAdd, w->desaturated) == kMissing
                                 ? " NOTRESIDENT" : ""),
                            (w->texturePath.empty() ? "" : " tex="), w->texturePath);
            }
            if (quiet > 0) {
                report("  and ", quiet, " more built, sized and on screen"
                            " (/fxcheck for the full roll call)");
            }
        }
    }

    if (widgetDumpLevel() && !dumped && framesSeen > 180) {
        dumped = true;
        // The screen it was laid out against, because a coordinate means
        // nothing without it: 1920 is the middle of one display and off
        // the edge of another.
        LOG_WARNING("WidgetDump: ", order.size(), " widgets drawn on ",
                    screenW, "x", screenH, " px, ", screenW / s, "x",
                    screenH / s, " units (scale ", s, "), ",
                    textures_.size(), " textures resident");
        for (const Widget* w : order) {
            LOG_WARNING("  ", (w->name.empty() ? "(unnamed)" : w->name),
                        " kind=", static_cast<int>(w->kind),
                        " rect=(", w->left, ",", w->bottom, " ", w->rectW, "x", w->rectH, ")",
                        " alpha=", w->effAlpha,
                        // Whether its art has actually reached the GPU. A
                        // texture with a correct rect and nothing uploaded
                        // draws nothing at all, and looks identical in a list
                        // of what was "drawn" to one that worked.
                        (w->kind == WidgetKind::Texture && !w->solidColor
                             ? (resident(w->texturePath, w->blendAdd, w->desaturated) == kMissing
                                    ? " NOTRESIDENT" : "")
                             : ""),
                        // The vertex colour multiplies the image, so a zero
                        // alpha here draws nothing while the widget's own alpha
                        // still reads one. And the UVs, because a collapsed
                        // pair samples a single pixel.
                        (w->kind == WidgetKind::Texture ? " rgba=" : ""),
                        (w->kind == WidgetKind::Texture ? w->color[0] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[1] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[2] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->color[3] : 0.0f),
                        (w->kind == WidgetKind::Texture ? " uv=" : ""),
                        (w->kind == WidgetKind::Texture ? w->texCoord[0] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[1] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[2] : 0.0f), ",",
                        (w->kind == WidgetKind::Texture ? w->texCoord[3] : 0.0f),
                        (w->texturePath.empty() ? "" : " tex="), w->texturePath,
                        (w->text.empty() ? "" : " text='"), w->text,
                        (w->text.empty() ? "" : "'"));
        }
        if (widgetDumpLevel() >= 2) {
            LOG_WARNING("WidgetDump: every named widget, drawn or not");
            for (size_t id = 1; id < tree.size(); ++id) {
                const Widget* w = tree.peek(static_cast<uint32_t>(id));
                if (!w || w->name.empty()) continue;
                LOG_WARNING("  ", w->name, " kind=", static_cast<int>(w->kind),
                            " rect=(", w->left, ",", w->bottom, " ",
                            w->rectW, "x", w->rectH, ")",
                            " anchors=", w->anchors.size(),
                            " shown=", w->shown ? 1 : 0,
                            " visible=", w->visible ? 1 : 0);
            }
        }
    }
}

void WidgetRenderer::draw(WidgetTree& tree, float screenW, float screenH) {
    // Cleared here rather than in layout(), which is the half that runs before
    // the frame's clicks are resolved. Emptying the list there and refilling it
    // here would leave nothing to click against in between, and a chat link
    // would never be hit at all. Clicks now test the rects this pass laid down
    // last frame - a frame behind, where a link that stopped being drawn stays
    // clickable for one more, which is the smaller of the two faults.
    tree.clearLinkRects();

    // Size the tooltips again, now that FrameXML has finished with them.
    //
    // Tooltips used to be sized in the layout stage; FrameXML adds to one
    // after that, from OnUpdate handlers which run between that stage and
    // this one.
    // The micro button's carries a latency and a framerate appended every
    // frame, so the pass that decides how tall it is has never seen the lines
    // it will be drawn with. Its box came out two lines tall while six were
    // painted, and the rest hung out of the bottom over the action bar.
    //
    // Growing the box here instead was not enough: a box drawn taller is
    // still a frame the solve placed at the wrong height, so the tooltip ran
    // off the bottom of the screen rather than growing upward from its
    // anchor the way it should. So it is re-sized and re-placed - sizing sets
    // the height and resolveWidget re-applies the anchors against it, which
    // is what moves a bottom-anchored tooltip up to make room.
    {
        // WOWEE_TOOLTIP_DIAG prints what each tooltip asked for and what the
        // solve gave it. Worth keeping: it is what finally showed that the
        // sizing pass was returning early on the frames that mattered, after
        // six rounds of reasoning about the code had each been wrong.
        const core::ScopedFrameStage tooltipStage("frameXml->draw/tooltips");
        static const bool tipDiag = std::getenv("WOWEE_TOOLTIP_DIAG") != nullptr;
        int seenTooltip = 0, seenVisible = 0, seenWithLines = 0, sized = 0;
        // The tooltips, found from the widgets handed out since the last
        // frame rather than by asking each of 22,000 widgets whether it is
        // one - which was 1.0ms a frame for the two dozen that are. Copied:
        // sizing a tooltip hands out widgets of its own.
        const auto isTooltip = [](const Widget& w) { return w.isTooltip; };
        const std::vector<uint32_t> tooltips =
            tree.touchedIndex(WidgetTree::TouchReader::Tooltips, isTooltip);
        if (widgetSweepVerifyEnabled()) {
            std::string first;
            const uint64_t missing =
                tree.missingFromIndex(WidgetTree::TouchReader::Tooltips, isTooltip, first);
            if (missing > 0) {
                LOG_ERROR("Widget verify: ", missing, " tooltips not in the index, first '",
                          first, "'");
            }
            core::noteFrameCount("widget verify: tooltip index mismatches", missing);
            for (const std::string& line : tree.verifyTracking()) {
                LOG_ERROR("Widget verify, before draw: ", line);
                core::noteFrameCount("widget verify: tracking faults before draw", 1);
            }
            core::noteFrameCount("widget verify: tracking faults before draw", 0);
        }
        for (const uint32_t id : tooltips) {
            Widget* w = tree.get(id);
            if (!w || !w->isTooltip) continue;
            ++seenTooltip;
            if (w->visible) ++seenVisible;
            if (!w->tooltipLines.empty()) ++seenWithLines;
            // Admit any shown tooltip whose parent chain is visible (including
            // tooltips re-owned via SetOwner after layout, where clearPoints ->
            // resolveWidget cleared w->visible while w->shown was transiently
            // false, and cursor tooltips awaiting their anchor below). Skip
            // tooltips hidden after layout so they do not resize or ghost-draw.
            const Widget* parent = w->parent != 0 ? tree.peek(w->parent) : nullptr;
            const bool shownInTree = w->shown && (!parent || parent->visibleChain);
            if (!shownInTree || w->tooltipLines.empty()) continue;
            // The same face the draw uses, not a different lookup: asking for
            // "frizqt__" here and falling back to ImGui's font skipped the
            // whole pass whenever that face was not loaded, which is why four
            // builds of this changed nothing at all.
            ImFont* tipFont = interfaceFaceOrDefault(w->fontFace);
            if (!tipFont) continue;
            ++sized;
            sizeTooltipWidget(w, tipFont, tree);
            if (w->tooltipAnchorCursor) {
                // Build 8606 anchors the tooltip bottom-center to the cursor.
                float x = ImGui::GetIO().MousePos.x;
                float y = ImGui::GetIO().MousePos.y;
                mouseToTreeSpace(x, y, screenH, tree.uiScale());
                const auto* root = tree.findByName("UIParent");
                assert(root);
                Anchor anchor;
                anchor.point = "BOTTOM";
                anchor.relativeTo = root->id;
                anchor.relativePoint = "BOTTOMLEFT";
                anchor.x = x / w->effScale;
                anchor.y = y / w->effScale;
                tree.clearPoints(w->id);
                tree.addPoint(w->id, anchor);
            }
            // Say so, or the re-place below does nothing.
            //
            // sizeTooltipWidget writes width and height as plain fields, and
            // resolveWidget refuses a widget whose generation already matches
            // - which after the frame's own layout pass it always does. So
            // the new height was recorded and never placed, the rect stayed a
            // frame behind the text, and the tooltip flicked between the size
            // it had and the size it wanted.
            tree.markLayoutDirty();
            const float wantW = w->width, wantH = w->height;
            tree.resolveSubtree(static_cast<uint32_t>(id));

            // What the tooltip asked for against what it got, a few times a
            // second. Four rounds of reasoning about this have each been
            // wrong; the numbers say whether the re-place happens at all,
            // whether the clamp fires, and which frame the rect belongs to.
            if (tipDiag) {
                static double saidAt = 0.0;
                const double now = core::appTimeSeconds();
                if (now - saidAt > 0.4) {
                    saidAt = now;
                    LOG_WARNING("tooltip '", w->name, "' lines=", w->tooltipLines.size(),
                                " rows=", [&]{ int r = 0; for (const auto& l : w->tooltipLines) r += l.lines; return r; }(),
                                " asked ", wantW, "x", wantH,
                                " got ", w->rectW, "x", w->rectH,
                                " at (", w->left, ",", w->bottom, ")",
                                " clamped=", w->clampedToScreen ? 1 : 0,
                                " screen=", screenW, "x", screenH,
                                " scale=", tree.uiScale());
                }
            }

            // Keeping it on screen is layoutWidgetSelf's job and it already
            // does it: GameTooltipTemplate declares clampedToScreen and the
            // solve pulls a clamped frame back inside. It could not fire
            // before only because the re-place above was being refused.
        }
        if (sized > 0) tree.refreshDrawOrder();
        // Said even when nothing matched, because "nothing matched" is what
        // the first run of this diagnostic reported by printing no lines at
        // all, and an absent line is indistinguishable from a diagnostic that
        // was never compiled in.
        if (tipDiag && seenVisible > 0) {
            static double sweepAt = 0.0;
            const double now = core::appTimeSeconds();
            if (now - sweepAt > 1.0) {
                sweepAt = now;
                LOG_WARNING("tooltip sweep: ", seenTooltip, " flagged, ",
                            seenVisible, " visible, ", seenWithLines,
                            " with lines, ", sized, " sized");
            }
        }
    }

    const auto& order = tree.drawOrder();
    if (order.empty()) return;

    // Resolve textures before recording anything, and only a few per frame.
    //
    // Uploading one ends in vkDeviceWaitIdle. Doing that from inside the draw
    // loop stalls the whole device in the middle of building a frame, which is
    // the shape of problem this renderer has already been bitten by once -
    // enough synchronous submits in a row and the main loop stalls, a fence wait
    // fails, and the device is lost. Hoisting them out means the wait happens
    // between frames instead of during one, and the budget means a screen full
    // of new art costs several quiet frames rather than one very long one.
    // Three, not eight.
    //
    // Each one is a BLP decode, a staging buffer, a copy and a wait - and the
    // batch around them is synchronous, so the whole cost lands inside
    // uiManager->render. A live log shows that stage reaching 186ms while the
    // terrain was uploading M2 instances on the same queue, and the device was
    // lost shortly after with images reported as never having left
    // VK_IMAGE_LAYOUT_UNDEFINED.
    //
    // FrameXML wants far more distinct art than this client's own interface
    // did - icons per spellbook tab, per tracking type, per dropdown entry -
    // so the budget that was comfortable before is now reached every frame
    // during a load. Spreading the same work over more frames costs a texture
    // appearing a frame or two later, which is invisible, and shortens each
    // stall to something that cannot sit across a driver's patience.
    constexpr int kUploadsPerFrame = 3;
    struct WantedTexture { const std::string* path; bool add; bool desaturated; };
    std::vector<WantedTexture> wanted;
    wanted.reserve(kUploadsPerFrame);
    auto want = [&](const std::string& path, bool add = false, bool desaturated = false) {
        if (static_cast<int>(wanted.size()) >= kUploadsPerFrame || path.empty()) return;
        if (cachedTexture(path, add, desaturated)) return;
        for (const auto& p : wanted)
            if (*p.path == path && p.add == add && p.desaturated == desaturated) return;
        wanted.push_back({&path, add, desaturated});
    };
    // An inline texture is named inside the text rather than in a field of
    // its own, so this pass never saw one: |TInterface\MoneyFrame\UI-GoldIcon|t
    // was parsed, given its width and drawn as nothing, because nothing had
    // ever asked for it to be uploaded. That is every coin on every sell
    // price, and the gap where each one belongs.
    //
    // The strings outlive the parse because `wanted` holds pointers into them
    // and is drained further down; a deque keeps those valid as it grows.
    std::deque<std::string> markupPaths;
    const auto wantMarkup = [&](const std::string& text) {
        // Cheap first: almost no label carries one, and parsing every string
        // on screen each frame to learn that would not pay.
        if (text.find("|T") == std::string::npos) return;
        for (const auto& run : parseMarkup(text)) {
            if (run.texture.empty()) continue;
            if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) return;
            if (cachedTexture(run.texture, false)) continue;
            markupPaths.push_back(run.texture);
            want(markupPaths.back());
        }
    };

    for (const Widget* w : order) {
        if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) break;
        if (w->kind == WidgetKind::Texture && !w->solidColor)
            want(w->texturePath, w->blendAdd, w->desaturated);
        if (!w->text.empty()) wantMarkup(w->text);
        for (const auto& line : w->tooltipLines) {
            wantMarkup(line.left);
            wantMarkup(line.right);
        }
        for (const auto& m : w->messages) wantMarkup(m.text);
        // A page's pictures are named in its HTML, which is neither a field
        // of their own nor a |T escape, so neither of the above sees them.
        if (w->isSimpleHtml && looksLikeSimpleHtml(w->text)) {
            for (const HtmlBlock& b : parseSimpleHtml(w->text)) {
                if (b.kind != HtmlBlock::Kind::Image) continue;
                if (static_cast<int>(wanted.size()) >= kUploadsPerFrame) break;
                if (cachedTexture(b.src, false)) continue;
                markupPaths.push_back(b.src);
                want(markupPaths.back());
            }
        }
        if (w->kind == WidgetKind::Frame) {
            if (w->hasBackdrop) { want(w->bgFile); want(w->edgeFile); }
            if (w->isStatusBar) want(w->barTexture);
            if (w->isSlider) want(w->thumbTexture);
            if (w->isCooldown && w->cooldownDrawEdge && w->cooldownDuration > 0.0) {
                static const std::string kCooldownEdgePath = "Interface\\Cooldown\\edge.blp";
                want(kCooldownEdgePath);
            }
        }
    }

    // One submit and one wait for the whole batch rather than one of each per
    // texture. Every upload used to be its own immediate submit, and with
    // FrameXML asking for hundreds of distinct files the seconds after a load
    // cost 70-140ms a frame. Batched, how many go in a frame stops mattering
    // much, which is why the budget can be larger and the burst shorter.
    //
    // Synchronous, because the draw below uses whatever was just uploaded; the
    // asynchronous form would let this frame sample an image whose copy has not
    // landed. Nothing to upload means no batch at all, so an idle frame does
    // not allocate a command buffer to record nothing into.
    if (!wanted.empty() && vkCtx_) {
        vkCtx_->beginUploadBatch();
        for (const auto& p : wanted) texture(*p.path, p.add, p.desaturated);
        vkCtx_->endUploadBatchSync();
    }

    // Interface units to pixels. The tree is laid out against a virtual screen
    // 768 units tall so a frame is the same apparent size on every display;
    // this is the one place that becomes pixels.
    const float s = tree.uiScale();

    // Instrumentation, not drawing.
    reportWidgetDiagnostics(tree, order, s, screenW, screenH);

    // Behind ImGui's own windows, so the existing interface stays on top while
    // the two coexist, but still over the 3D scene.
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!dl) return;

    // Level 5 draws ImGui's own font atlas through this same call, at a fixed
    // place. It is the one texture ImGui is certain to have uploaded, so it
    // separates two things that look identical from outside: whether AddImage
    // works on this draw list at all, and whether the descriptor sets this
    // renderer uploads are good. If the glyph sheet appears, the call is fine
    // and the textures are not.
    if (widgetDumpLevel() >= 5) {
        dl->AddImage(ImGui::GetIO().Fonts->TexRef, ImVec2(40.0f, 40.0f),
                     ImVec2(440.0f, 440.0f));
    }

    for (const Widget* w : order) {
        // Walk the live ancestor chain so a parent hidden, emptied, or faded
        // after layout() (such as GameTooltip + GameTooltipStatusBar during
        // world mouseover leave or FadeOut) hides or dims all its descendants
        // on the exact same frame instead of leaving orphaned children lit.
        bool chainShown = true;
        float liveEffAlpha = 1.0f;
        for (const Widget* anc = w; anc != nullptr;
             anc = anc->parent ? tree.peek(anc->parent) : nullptr) {
            if (!anc->shown ||
                (anc->objectType == "GameTooltip" && anc->tooltipLines.empty())) {
                chainShown = false;
                break;
            }
            liveEffAlpha *= anc->alpha;
        }
        if (!chainShown || liveEffAlpha <= 0.0f) continue;
        if (std::fabs(liveEffAlpha - w->effAlpha) > 1.0e-5f) {
            if (Widget* mut = tree.untracked(w->id)) mut->effAlpha = liveEffAlpha;
        }
        // Fullscreen dialogs and tooltips must also cover embedded ImGui maps.
        dl = (w->effStrata >= FrameStrata::FullscreenDialog ||
              (w->effStrata >= FrameStrata::Fullscreen && w->kind == WidgetKind::FontString))
            ? ImGui::GetForegroundDrawList() : ImGui::GetBackgroundDrawList();
        // Anything inside a scroll frame is bounded by it. Without this a
        // scroll child taller than its window draws over everything above and
        // below, which is not a window onto it at all.
        bool clipped = false;
        if (w->clipTo != 0) {
            if (const Widget* clip = tree.peek(w->clipTo)) {
                // A clip that does not overlap what it is clipping removes it
                // from the screen entirely, and leaves no other trace: the
                // frame is shown, sized, positioned and simply not there.
                //
                // Every NPC dialog puts its text inside a scroll frame and the
                // vendor does not, which is the one thing the blank ones share.
                // Said once per clipping frame so a real mismatch names itself
                // instead of being inferred from what is missing.
                // Sideways only, or on both axes at once.
                //
                // A miss on the vertical alone is ordinary and is the whole
                // point of a scroll frame: the child is taller than its window
                // and the part above or below is meant to be out of sight until
                // it is scrolled to. Reporting that called every scrolled list
                // in the interface a fault - a macro button eighty pixels below
                // its own window, sitting exactly where it belongs. A
                // diagnostic that fires on correct behaviour is worse than none,
                // because the next real one is read as more of the same.
                //
                // Nothing scrolls back into view from beside its window, so a
                // horizontal miss is always wrong.
                const bool overlapsX =
                    w->left < clip->left + clip->rectW &&
                    w->left + w->rectW > clip->left;
                const bool overlapsY =
                    w->bottom < clip->bottom + clip->rectH &&
                    w->bottom + w->rectH > clip->bottom;
                if (!overlapsX && w->visible && w->rectW > 0.0f && w->rectH > 0.0f) {
                    static std::set<uint32_t> saidClipped;
                    if (saidClipped.insert(w->clipTo).second) {
                        LOG_WARNING(
                            "Clip: '", w->name.empty() ? "(unnamed)" : w->name,
                            "' at (", w->left, ",", w->bottom, " ", w->rectW,
                            "x", w->rectH, ") is entirely outside '",
                            clip->name.empty() ? "(unnamed)" : clip->name,
                            "' at (", clip->left, ",", clip->bottom, " ",
                            clip->rectW, "x", clip->rectH,
                            ")", overlapsY ? " - off to the side of its own "
                                             "window, which nothing scrolls back"
                                           : " - outside it on both axes",
                            "; it is shown and clipped away");
                    }
                }
                // On whole pixels, chosen the way build 8606 chooses them
                // (native_pixel_rules.hpp): glyphs keep every column the frame
                // touches, textures stop on rounded edges. Handing ImGui the
                // fractional rect let the Vulkan backend truncate both corners,
                // which moved the left edge onto a column the original leaves
                // to the text - the raid information list lost the first
                // letter of every line to it.
                const float cx0 = clip->left * s, cx1 = (clip->left + clip->rectW) * s;
                const float cy0 = screenH - (clip->bottom + clip->rectH) * s;
                const float cy1 = screenH - clip->bottom * s;
                const bool glyphs = w->kind == WidgetKind::FontString;
                const PixelSpan cols = glyphs ? scrollClipTextColumns(cx0, cx1)
                                              : scrollClipTextureSpan(cx0, cx1);
                const PixelSpan rows = glyphs ? scrollClipTextRows(cy0, cy1)
                                              : scrollClipTextureSpan(cy0, cy1);
                dl->PushClipRect(ImVec2(static_cast<float>(cols.first), static_cast<float>(rows.first)),
                                 ImVec2(static_cast<float>(cols.last + 1), static_cast<float>(rows.last + 1)),
                                 true);
                clipped = true;
            }
        }
        struct ClipGuard {
            ImDrawList* dl; bool on;
            ~ClipGuard() { if (on) dl->PopClipRect(); }
        } clipGuard{.dl = dl, .on = clipped};

        // WoW measures from the bottom-left and upward; the screen measures from
        // the top-left and downward. Flip here, at the one place it matters, so
        // every anchor rule upstream reads the way Blizzard documents it.
        // A rect that is not finite, or larger than any screen, is not drawn.
        //
        // ImGui takes these straight into vertex positions, and a triangle
        // with an infinity or a NaN in it is one the rasteriser can chew on
        // until the driver's watchdog resets the device - which surfaces as
        // several seconds inside endFrame and then VK_ERROR_DEVICE_LOST, with
        // nothing to say which frame did it. Named once so there is.
        {
            const float vals[4] = {w->left, w->bottom, w->rectW, w->rectH};
            bool sane = true;
            for (float v : vals) {
                if (!std::isfinite(v) || std::fabs(v) > 1.0e6f) { sane = false; break; }
            }
            if (!sane) {
                static std::set<uint32_t> reported;
                if (reported.insert(w->id).second) {
                    LOG_WARNING("Not drawing '",
                                w->name.empty() ? "(unnamed)" : w->name.c_str(),
                                "': its rect is (", w->left, ", ", w->bottom, " ",
                                w->rectW, "x", w->rectH,
                                ") - a value like that reaches the rasteriser as "
                                "geometry it may never finish");
                }
                continue;
            }
        }

        const float x0 = w->left * s;
        const float y0 = screenH - (w->bottom + w->rectH) * s;
        const float x1 = (w->left + w->rectW) * s;
        const float y1 = screenH - w->bottom * s;

        // Pixels per unit for what is drawn *inside* this widget: the
        // interface's scale, and the frame's own scale on top of it.
        //
        // The rect above already carries the frame's scale - left and rectW
        // come out of a layout that multiplied by it - so anything else
        // measured in the frame's own units has to be scaled the same way or
        // it is drawn to a different ruler than the box it is drawn in. A font
        // height is exactly that, and it was being scaled by the interface
        // alone.
        //
        // The world map is where it shows. Its quest pane is at 0.9, so every
        // label in it was drawn a ninth too large for a box a ninth too small,
        // wrapped to more lines than the sizing pass had counted, and - a font
        // string is centred in its box - was lifted clear of that box and over
        // the heading above it. The quest title sat on its own objectives and
        // "Description" sat on its own first line.
        const float ws = s * (w->effScale > 0.0f ? w->effScale : 1.0f);

        if (w->kind == WidgetKind::Frame) {
            // Whatever the client rendered for it, under its own regions -
            // a model frame is a window onto a scene and the art around it
            // belongs on top. Off-screen CharacterPreview render targets store
            // premultiplied RGBA (coverage alpha in A, premultiplied surface +
            // additive glow photons in RGB), so composite with ONE,
            // ONE_MINUS_SRC_ALPHA instead of ImGui's straight-alpha pipeline.
            if (w->externalTexture != 0) {
                if (vkCtx_) {
                    const bool desaturated = w->desaturated;
                    dl->AddCallback(desaturated ? +[](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          context->getImGuiPremultipliedPipeline(state->PipelineLayout, true));
                    } : +[](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          context->getImGuiPremultipliedPipeline(state->PipelineLayout, false));
                    }, vkCtx_);
                }
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - the widget holds
                // the handle as an integer and ImTextureID is a pointer, so
                // the cast is the API boundary rather than a choice.
                dl->AddImage(reinterpret_cast<ImTextureID>(
                                 reinterpret_cast<VkDescriptorSet>(w->externalTexture)),
                             ImVec2(x0, y0), ImVec2(x1, y1),
                             ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
                             packColor(w->color, w->effAlpha));
                if (vkCtx_) {
                    dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                }
            }
            if (w->isAutoCastShine) {
                if (!autoCastShineLoaded_ && assets_) {
                    autoCastShineLoaded_ = true;
                    const auto m2Bytes = assets_->readFile("Interface\\Buttons\\UI-AutoCastButton.m2");
                    if (!m2Bytes.empty()) {
                        const auto m2Model = pipeline::M2Loader::load(m2Bytes);
                        autoCastShineModel_ = AutoCastShineModel::fromM2(m2Model);
                    }
                    if (!autoCastShineModel_.isValid()) {
                        LOG_WARNING("Failed to load Interface\\Buttons\\UI-AutoCastButton.m2 for autocast shine");
                    }
                }
                if (autoCastShineModel_.isValid()) {
                    const VkDescriptorSet starTex = texture(autoCastShineModel_.texturePath, /*add=*/true);
                    if (starTex != VK_NULL_HANDLE) {
                        autoCastShineModel_.evaluateSprites(
                            ImGui::GetTime(), x0, y0, x1, y1, w->modelScale, w->effAlpha,
                            autoCastShineScratch_);
                        if (!autoCastShineScratch_.empty()) {
                            dl->PushClipRect(ImVec2(x0, y0), ImVec2(x1, y1), true);
                            dl->AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
                                auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                                    ImGui::GetPlatformIO().Renderer_RenderState);
                                assert(state);
                                auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                                vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                                  context->getImGuiAdditivePipeline(state->PipelineLayout));
                            }, vkCtx_);

                            const ImTextureID texId = reinterpret_cast<ImTextureID>(starTex);
                            constexpr ImVec2 uv0(0.0f, 0.0f);
                            constexpr ImVec2 uv1(1.0f, 0.0f);
                            constexpr ImVec2 uv2(1.0f, 1.0f);
                            constexpr ImVec2 uv3(0.0f, 1.0f);

                            for (const auto& sp : autoCastShineScratch_) {
                                const float cs = std::cos(sp.rotation) * sp.halfSize;
                                const float sn = std::sin(sp.rotation) * sp.halfSize;
                                const ImVec2 p0(sp.x - cs + sn, sp.y - sn - cs);
                                const ImVec2 p1(sp.x + cs + sn, sp.y + sn - cs);
                                const ImVec2 p2(sp.x + cs - sn, sp.y + sn + cs);
                                const ImVec2 p3(sp.x - cs - sn, sp.y - sn + cs);
                                const ImU32 col = IM_COL32(
                                    static_cast<int>(sp.r * 255.0f + 0.5f),
                                    static_cast<int>(sp.g * 255.0f + 0.5f),
                                    static_cast<int>(sp.b * 255.0f + 0.5f),
                                    static_cast<int>(sp.a * 255.0f + 0.5f));
                                dl->AddImageQuad(texId, p0, p1, p2, p3, uv0, uv1, uv2, uv3, col);
                            }

                            dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
                            dl->PopClipRect();
                        }
                    }
                }
            }
            // A tooltip's rows, counted once: the box below is drawn to hold
            // them and the text further down is laid out by them.
            //
            // Not read back from Widget::lines, which sizeTooltipWidget fills
            // during the layout stage. FrameXML adds to this tooltip after
            // that - the micro button's carries a latency and a framerate
            // appended every frame - so by the time it is drawn there are
            // lines the sizing pass never saw, each still carrying the
            // default of one row. A paragraph wrapping to four advanced by
            // one, the next block landed in the middle of it, and the box was
            // drawn for the two lines the sizing pass did see while the other
            // four spilled out of the bottom onto the action bar.
            const bool isGameTooltip = w->isTooltip &&
                                       w->objectType == "GameTooltip" &&
                                       !w->tooltipLines.empty();
            TooltipLayout tipLayout;
            float tipHeight = 0.0f;
            if (isGameTooltip) {
                resolveTooltipLineFonts(*w, tree, ws);
                if (interfaceNativeFace(w->tooltipLines.front().fontFace)) {
                    tipLayout = layoutTooltipLines(*w, ws);
                    tipHeight = tipLayout.heightUnits() * ws;
                }
            }

            // The box, grown to hold them and then moved up until it fits.
            //
            // Grown rather than corrected in the rect, because the rect is
            // what everything else measured against this frame has already
            // been placed from. Moved because the micro button sits on the
            // bottom edge of the screen and its tooltip is anchored to it: no
            // amount of getting the height right stops a frame anchored there
            // from reaching past the bottom, it only changes how far past.
            //
            // This is the last word on where the tooltip is drawn, on purpose.
            // The sizing pass, the anchor solve and the clamp all have a say
            // in the rect and between them they kept producing one that ran
            // off the screen; whatever they decide, what gets painted is on
            // screen.
            float boxY0 = y0;
            float boxY1 = y1;
            if (isGameTooltip) {
                if (tipHeight > boxY1 - boxY0) boxY1 = boxY0 + tipHeight;
                if (boxY1 > screenH) {
                    const float lift = std::min(boxY1 - screenH, boxY0);
                    boxY0 -= lift;
                    boxY1 -= lift;
                }
            }

            // With the frame's own scale in it: a backdrop's insets and edge
            // size are in the frame's units, the same as a font height, and a
            // scaled frame's border is drawn to the same ruler as its rect.
            if (w->hasBackdrop) drawBackdrop(dl, *w, ws, x0, boxY0, x1, boxY1);
            if (w->isStatusBar) drawStatusBar(dl, tree, *w, x0, y0, x1, y1);
            if (w->isSlider) drawSlider(dl, *w, x0, y0, x1, y1);
            if (w->isCooldown) drawCooldown(dl, *w, x0, y0, x1, y1);
            // A tooltip reads downward from the top, which is the other way
            // round from chat.
            if (isGameTooltip && tipLayout.lines.size() == w->tooltipLines.size()) {
                // Whole pixels, as the original lays text out (placeTextLine).
                const float left = placeTextLine(x0 + kTooltipTextInset * ws, 0.0f, 0.0f, 0.0f, "LEFT");
                float y = boxY0 + kTooltipTextInset * ws;
                for (size_t i = 0; i < w->tooltipLines.size(); ++i) {
                    const auto& line = w->tooltipLines[i];
                    const auto& laid = tipLayout.lines[i];
                    ImFont* font = interfaceFaceOrDefault(line.fontFace);
                    const NativeTextMeasure m = interfaceTextMeasure(line.fontFace, laid.pixelHeight);
                    float lc[4] = {line.lc[0], line.lc[1], line.lc[2], line.lc[3]};
                    float rowY = textOriginY(y);
                    for (const auto& row : laid.rows) {
                        drawNativeRow(dl, font, m, left, rowY, row.runs,
                                      packColor(lc, w->effAlpha), w->effAlpha, ws);
                        rowY += static_cast<float>(laid.pixelHeight);
                    }
                    if (!line.right.empty()) {
                        float rc[4] = {line.rc[0], line.rc[1], line.rc[2], line.rc[3]};
                        const auto rightRuns = parseMarkup(withRealBreaks(line.right));
                        drawNativeRow(dl, font, m, left + tipLayout.contentWidth - laid.rightWidth,
                                      textOriginY(y), rightRuns, packColor(rc, w->effAlpha),
                                      w->effAlpha, ws);
                    }
                    y += laid.advanceUnits(ws) * ws;
                }
            }

            // MessageFrame and ScrollingMessageFrame lines (see
            // ui/message_frame_layout.hpp): insertMode="TOP" draws newest down
            // from y0; insertMode="BOTTOM" draws newest upward from y1 on
            // ScrollingMessageFrame and from the last whole slot on MessageFrame.
            if (w->isMessageFrame && !w->messages.empty()) {
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float effScale = w->effScale > 0.0f ? w->effScale : 1.0f;
                const float size = interfaceFontSize(w->fontHeight, ws) * ws;
                const int pixelHeight = static_cast<int>(std::floor(size + 0.5f));
                const int outlinePx = outlinePixelsForFlag(w->fontOutline);
                const NativeTextMeasure measure = interfaceTextMeasure(font, pixelHeight, outlinePx);
                assert(measure.face && "interface text is drawn in a registered interface face");
                const int spacePx = spacingPixels(w->lineSpacing, ws);
                const float shadowPx = static_cast<float>(shadowPixels(w->hasShadow ? w->shadowX : 0.0f, ws));
                const float boxW = x1 - x0;
                const float wrapW = boxW > size ? boxW : 0.0f;
                const float indent = w->indentedWordWrap ? size : 0.0f;
                auto lineCount = [&](size_t idx) {
                    if (wrapW <= 0.0f) return size_t{1};
                    const auto lines = wrapTextNative(
                        parseMarkup(w->messages[idx].text, /*allowPipeNewline=*/false), wrapW - shadowPx, false, measure,
                        [&](const WrapRun& run) { return nativeTextureWidth(run, pixelHeight, ws); },
                        indent);
                    return lines.empty() ? size_t{1} : lines.size();
                };
                const bool plainMessageFrame = (w->objectType == "MessageFrame");
                const auto placed = placeMessageFrameLines(
                    y0, y1, size, pixelHeight, spacePx, w->messagePadding * ws, effScale,
                    plainMessageFrame, w->messagesInsertTop, w->messageScroll, w->messages.size(),
                    [&](size_t idx) { return w->messages[idx].color[3] > 0.0f; },
                    lineCount);
                for (const PlacedMessage& pm : placed) {
                    const auto& m = w->messages[pm.index];
                    const float msgAlpha = w->effAlpha * m.color[3];
                    float rgb[4] = {m.color[0], m.color[1], m.color[2], 1.0f};
                    ImFont* outFont = (outlinePx > 0) ? interfaceOutlinedFace(font, outlinePx) : nullptr;
                    if (outlinePx > 0 && !outFont) {
                        const uint32_t outlineCol = IM_COL32(
                            0, 0, 0, static_cast<int>(std::clamp(msgAlpha, 0.0f, 1.0f) * 255.0f + 0.5f));
                        const int maxRing = (outlinePx >= 2 && pixelHeight >= 16) ? 2 : 1;
                        for (int r = maxRing; r >= 1; --r) {
                            const float d = static_cast<float>(r);
                            const ImVec2 around[8] = {
                                {-d, 0}, {d, 0}, {0, -d}, {0, d},
                                {-d, -d}, {d, -d}, {-d, d}, {d, d},
                            };
                            for (const ImVec2& o : around) {
                                drawMarkupText(dl, font, size, ws, ImVec2(x0 + o.x, pm.top + o.y),
                                               outlineCol, msgAlpha, m.text, wrapW, false,
                                               w->justifyH.c_str(), true, nullptr, 0, -1.0f, 0.0f,
                                               indent, pm.rowHeight, shadowPx, boxW, outlinePx, false);
                            }
                        }
                    }
                    if (w->hasShadow) {
                        float sc[4] = {w->shadowColor[0], w->shadowColor[1],
                                       w->shadowColor[2], w->shadowColor[3]};
                        drawMarkupText(dl, font, size, ws,
                                       ImVec2(x0 + std::round(w->shadowX * ws),
                                              pm.top + std::round(-w->shadowY * ws)),
                                       packColor(sc, msgAlpha), msgAlpha, m.text, wrapW, false,
                                       w->justifyH.c_str(), true, nullptr, 0, -1.0f, 0.0f,
                                       indent, pm.rowHeight, shadowPx, boxW, outlinePx, false);
                    }
                    drawMarkupText(dl, outFont ? outFont : font, size, ws, ImVec2(x0, pm.top),
                                   packColor(rgb, msgAlpha), msgAlpha, m.text, wrapW, false,
                                   w->justifyH.c_str(), false, &tree, w->id, -1.0f, 0.0f,
                                   indent, pm.rowHeight, shadowPx, boxW, outlinePx, false);
                }
                const int painted = static_cast<int>(placed.size());
                const float lineH = static_cast<float>(pixelHeight + spacePx) + w->messagePadding * ws;
                // A window holding lines and painting none of them.
                //
                // Reported as no visible text at all in the chat window, and
                // every way of asking from outside says it is fine: the frame
                // is shown, sized, in the draw order, its lines are there and
                // lit. The harness agrees, because the harness never draws.
                // This is the one place that knows the difference, so it is the
                // one place that can say which of the reasons it was.
                //
                // Once per frame per session - it means nothing is on screen,
                // so it cannot be noisy for long.
                if (painted == 0) {
                    int lit = 0;
                    for (const auto& m : w->messages) {
                        if (m.color[3] > 0.0f) ++lit;
                    }
                    // A frame that fades its lines and has none left lit is
                    // doing its job, not failing at it - UIErrorsFrame holds
                    // errors for five seconds and is supposed to end up empty.
                    // The fault is lines that are lit and still not painted,
                    // or any line at all in a frame that never fades.
                    const bool fadesAndHasFaded = w->messageFading && lit == 0;
                    static std::set<uint32_t> saidBlank;
                    if (!fadesAndHasFaded && saidBlank.insert(w->id).second) {
                        LOG_WARNING("'", w->name.empty() ? "(unnamed)" : w->name,
                                    "' holds ", w->messages.size(),
                                    " message(s), ", lit,
                                    " still lit, and painted none: box is (",
                                    x0, ",", y0, " to ", x1, ",", y1,
                                    "), line height ", lineH, ", scrolled back ",
                                    w->messageScroll,
                                    " - if the box has no height there is "
                                    "nowhere to draw, and if nothing is lit "
                                    "they have all faded");
                    }
                }
            }

            // A page of text held by the frame itself.
            //
            // ItemTextFrame's page is a SimpleHTML, and FrameXML fills it with
            // ItemTextPageText:SetText(body). The words were stored on the
            // widget and read back correctly, and nothing drew them: text is
            // painted for a FontString, and this is a Frame. So every letter,
            // book, sign and plaque opened to a blank page.
            //
            // Wrapped to the frame, like a message frame's lines and unlike a
            // font string's, because the page has a width and the text has to
            // live inside it. Top down, since a page is read from the top.
            if (w->isSimpleHtml) {
                // Said once per frame, because a blank page has been diagnosed
                // twice from the source and been wrong both times. Everything
                // this reports read correctly when asked from outside - the
                // text is stored, the font resolves, the box has a size - so
                // the one thing left to learn is what the renderer holds at the
                // moment it would paint.
                static std::set<uint32_t> saidHtml;
                if (saidHtml.insert(w->id).second) {
                    LOG_WARNING("SimpleHTML '",
                                w->name.empty() ? "(unnamed)" : w->name,
                                "': ", w->text.size(), " chars, box (", x0, ",",
                                y0, " to ", x1, ",", y1, "), font height ",
                                w->fontHeight, " scaled ",
                                interfaceFontSize(w->fontHeight, s) * s,
                                ", colour a=", w->color[3], " alpha=", w->effAlpha,
                                ", visible=", w->visible ? 1 : 0);
                }
            }
            if (w->isSimpleHtml && looksLikeSimpleHtml(w->text)) {
                drawSimpleHtml(dl, tree, *w, ws, x0, y0, x1);
            } else if (w->isSimpleHtml && !w->text.empty()) {
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float size = interfaceFontSize(w->fontHeight, ws) * ws;
                const float wrapW = (x1 - x0) > size ? (x1 - x0) : 0.0f;
                // The shadow under the words, the single offset copy a font
                // string draws, for the same reason it does.
                if (w->hasShadow) {
                    float sc[4] = {w->shadowColor[0], w->shadowColor[1],
                                   w->shadowColor[2], w->shadowColor[3]};
                    drawMarkupText(dl, font, size, ws,
                                   ImVec2(x0 + std::round(w->shadowX * ws), y0 + std::round(-w->shadowY * ws)),
                                   packColor(sc, w->effAlpha * w->shadowColor[3]),
                                   w->effAlpha, w->text, wrapW, false,
                                   w->justifyH.c_str(), true);
                }
                drawMarkupText(dl, font, size, ws, ImVec2(x0, y0),
                               packColor(w->color, w->effAlpha), w->effAlpha, w->text,
                               wrapW, false, w->justifyH.c_str(), false,
                               &tree, w->id);
            }

            if (w->isEditBox) {
                // Its own text, drawn where a label would be, with a caret
                // while it has focus so it is clear which box is listening.
                ImFont* font = interfaceFaceOrDefault(w->fontFace);
                const float size = interfaceFontSize(w->fontHeight, ws) * ws;
                const uint32_t col = packColor(w->color, w->effAlpha);
                // Between the top and bottom insets rather than the whole
                // frame, so a box with art above its text does not sit high.
                const float boxTop = y0 + w->textInsetTop * s;
                const float boxBottom = y1 - w->textInsetBottom * s;
                // A multi-line box (the macro body, the mail body) writes from
                // its top-left corner down, wrapping at its width, as native
                // 2.4.3 does; a single line sits centred between the insets.
                const bool multi = w->editMultiLine;
                const int pixelHeight = static_cast<int>(std::floor(size + 0.5f));
                const NativeTextMeasure measure = interfaceTextMeasure(font, pixelHeight);
                assert(measure.face && "interface text is drawn in a registered interface face");
                const auto textureWidth = [&](const WrapRun& run) {
                    return nativeTextureWidth(run, pixelHeight, ws);
                };
                const float ty = multi ? boxTop
                                       : std::round(boxTop + ((boxBottom - boxTop) - static_cast<float>(pixelHeight)) * 0.5f);
                const float pad = w->textInsetLeft * s;
                const float viewW = std::max(0.0f, (x1 - x0) - pad - w->textInsetRight * s);
                const float wrapW = multi ? std::max(1.0f, viewW) : 0.0f;
                // A multi-line box steps one line per rasterized font height
                // plus any configured line spacing, as native 2.4.3 does:
                // MacroFrameText (FRIZQT 10) is 9.6 units a line at 1280x720.
                const float linePx = multi
                    ? static_cast<float>(nativePixelHeight(w->fontHeight, ws) + spacingPixels(w->lineSpacing, ws))
                    : 0.0f;
                const auto editLayout = layoutEditLines(
                    w->editText, wrapW, measure, textureWidth, w->editPassword);
                if (multi) {
                    w->editContentH = static_cast<float>(editLayout.size()) * linePx / ws;
                }
                const size_t clampedPos = std::min(w->cursorPos, w->editText.size());
                const EditCaretPos cpos = locateEditCaret(editLayout, clampedPos);
                float scrollPx = 0.0f;
                if (!multi) {
                    const float textW = (!editLayout.empty() && !editLayout[0].cells.empty())
                        ? editLayout[0].cells.back().x1 : 0.0f;
                    scrollPx = computeEditScrollX(
                        w->editScrollX * ws, cpos.x, textW, viewW, w->editFocused);
                    w->editScrollX = ws > 0.0f ? (scrollPx / ws) : 0.0f;
                } else {
                    w->editScrollX = 0.0f;
                }
                const float clipX0 = std::min(x0 + pad, x1);
                const float clipX1 = std::max(clipX0, x1 - w->textInsetRight * s);
                const float lineOriginX = placeTextLine(x0 + pad, 0.0f, 0.0f, 0.0f, "LEFT") - scrollPx;
                const float originY = textOriginY(ty);
                dl->PushClipRect(ImVec2(clipX0, y0), ImVec2(clipX1, y1), true);
                if (w->editFocused && w->hasSelection && w->selEnd > w->selStart) {
                    const float selLineStep = multi ? linePx : static_cast<float>(pixelHeight);
                    const auto spans = editSelectionSpans(editLayout, w->selStart, w->selEnd);
                    for (const auto& sp : spans) {
                        const float ry = originY + static_cast<float>(sp.lineIdx) * selLineStep;
                        dl->AddRectFilled(
                            ImVec2(lineOriginX + sp.x0, ry),
                            ImVec2(lineOriginX + sp.x1, ry + static_cast<float>(pixelHeight)),
                            IM_COL32(160, 160, 160, 140));
                    }
                }
                if (!w->editText.empty()) {
                    const std::string maskedStorage =
                        w->editPassword ? maskPasswordText(w->editText) : std::string();
                    const std::string& drawnText = w->editPassword ? maskedStorage : w->editText;
                    // The shadow first, under the words, as a font string's
                    // is. ChatFontNormal declares one and every edit box in
                    // the interface inherits it, and this path drew none - so
                    // what the player typed was thin pale ARIALN over the
                    // world with nothing behind it to lift it off.
                    if (w->hasShadow) {
                        float sc[4] = {w->shadowColor[0], w->shadowColor[1],
                                       w->shadowColor[2], w->shadowColor[3]};
                        drawMarkupText(dl, font, size, ws,
                                       ImVec2(x0 + pad - scrollPx + std::round(w->shadowX * ws),
                                              ty + std::round(-w->shadowY * ws)),
                                       packColor(sc, w->effAlpha * w->shadowColor[3]),
                                       w->effAlpha, drawnText, wrapW, false,
                                       nullptr, true, nullptr, 0, -1.0f, 0.0f, 0.0f, linePx);
                    }
                    // Through the markup parser like everything else. An edit
                    // box holds what the player typed, which used to mean plain
                    // words - but shift-clicking a link puts the whole
                    // "|Hitem:3299|h[Fractured Canine]|h" into it, and drawn
                    // raw that is what the player sees themselves typing.
                    // Links are only clickable at all as of this branch, so
                    // this became reachable at the same moment.
                    drawMarkupText(dl, font, size, ws, ImVec2(x0 + pad - scrollPx, ty), col,
                                   w->effAlpha, drawnText, wrapW, false, nullptr, false,
                                   nullptr, 0, -1.0f, 0.0f, 0.0f, linePx);
                }
                if (w->editFocused) {
                    const float caretY = multi ? (ty + static_cast<float>(cpos.lineIdx) * linePx) : ty;
                    const float cx = lineOriginX + cpos.x;
                    dl->AddLine(ImVec2(cx, textOriginY(caretY)),
                                ImVec2(cx, textOriginY(caretY) + static_cast<float>(pixelHeight)), col);
                }
                dl->PopClipRect();
            }
            continue;
        }

        // Level 3 outlines every widget where it believes it is. If the
        // outlines appear and the art does not, the images are the problem; if
        // neither appears, the whole layer is being covered or discarded. That
        // is two possibilities told apart by looking, rather than inferred from
        // a screenshot.
        if (widgetDumpLevel() >= 3) {
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(255, 0, 255, 200));
        }
        // Level 4 paints every widget solid instead of drawing its art. An
        // outline can be missed against a busy scene and dark art can be
        // mistaken for nothing at all; a solid block either covers the bottom
        // of the screen or it does not, and that answers whether these pixels
        // are reached without anyone having to squint at a screenshot.
        if (widgetDumpLevel() >= 4) {
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                              IM_COL32(255, 0, 255, 255));
            continue;
        }

        if (w->kind == WidgetKind::Texture &&
            w->colorRole != Widget::ColorRole::None) {
            // The colour picker's own art, which no file supplies: a wheel of
            // every hue and a bar of every brightness, both of them a function
            // of the colour the ColorSelect parent is holding rather than an
            // image of anything.
            const Widget* picker = tree.peek(w->parent);
            if (!picker) continue;
            drawColorPicker(dl, tree, *w, *picker, screenH, x0, y0, x1, y1);
            continue;
        }

        if (w->kind == WidgetKind::Texture) {
            // A colour set with SetTexture(r,g,b) fills; a texture with no
            // file at all draws nothing. Treating the second as the first
            // painted every undecided region in the default white, which for a
            // full-width backdrop is a white slab across the screen.
            if (w->solidColor) {
                // The solid colour is the texture; the vertex colour or
                // gradient tints it, as it tints an image.
                auto c = cornerColors(*w, w->effAlpha);
                for (auto& corner : c) {
                    const ImVec4 v = ImGui::ColorConvertU32ToFloat4(corner);
                    corner = ImGui::ColorConvertFloat4ToU32(ImVec4(v.x * w->solidTexel[0], v.y * w->solidTexel[1],
                                                                   v.z * w->solidTexel[2], v.w * w->solidTexel[3]));
                }
                dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), c[0], c[1], c[2], c[3]);
                continue;
            }
            // A texture the client renders into has no file and does not need
            // one, so the "nothing to draw" test has to come after that and not
            // before it. Ahead of it, the player's portrait was discarded every
            // frame: PlayerPortrait is declared in playerframe.xml with no file
            // because the picture is a character rendered offscreen, which is
            // exactly what an undecided texture looks like from here. The
            // paperdoll survived only because CharacterModelFrame is a Frame
            // rather than a Texture and takes a different branch.
            if (w->texturePath.empty() && w->externalTexture == 0) continue;
            VkDescriptorSet tex = VK_NULL_HANDLE;
            if (w->externalTexture != 0) {
                // Supplied by the client, and only valid for as long as it says
                // so - a portrait's render target is recreated when the window
                // resizes, and the widget is told each frame rather than
                // holding a handle of its own.
                // NOLINTNEXTLINE(performance-no-int-to-ptr) - as above, the
                // handle is stored as an integer and VkDescriptorSet is a
                // pointer.
                tex = reinterpret_cast<VkDescriptorSet>(w->externalTexture);
            } else {
                // Only what is already resident. Anything still queued draws on
                // a later frame rather than forcing an upload here.
                const VkDescriptorSet* set =
                    cachedTexture(w->texturePath, w->blendAdd, w->desaturated);
                if (!set || *set == kMissing) continue;
                tex = *set;
            }
            if (tex == VK_NULL_HANDLE) continue;
            // SetTexCoord is left/right/top/bottom in WoW's own order, and its
            // vertical sense already matches the image, so it passes through.
            //
            // Except for a texture the client supplied: those coordinates were
            // chosen for the file the interface believes is there, and this is
            // a whole image rendered in its place. Applying them cropped the
            // player's portrait to whichever quarter of the class-circle atlas
            // SetPortraitTexture had picked out.
            //
            // What those coordinates were doing, though, still has to happen.
            // MicroButtonPortrait crops 0.2-0.8 across to fit a square face
            // into an 18x25 slot; ignoring that and drawing the whole image
            // into the slot squeezed the character narrow. So a live texture
            // is cropped to the shape of the frame instead of to numbers meant
            // for another file - the same trim, decided from what is actually
            // being drawn. A square frame takes the whole image, which is every
            // portrait frame in the interface but this one.
            const bool live = (w->externalTexture != 0);
            ImVec2 uv0 = live ? ImVec2(0.0f, 0.0f)
                              : ImVec2(w->texCoord[0], w->texCoord[2]);
            ImVec2 uv1 = live ? ImVec2(1.0f, 1.0f)
                              : ImVec2(w->texCoord[1], w->texCoord[3]);
            if (live) {
                const float rectW = x1 - x0;
                const float rectH = y1 - y0;
                if (rectW > 0.0f && rectH > 0.0f) {
                    // Fit the square source into the frame's shape without
                    // distortion or sampling outside it. Sampling a centred
                    // UV window maps a region of the source onto the frame;
                    // for that region to keep the frame's aspect (rectW/rectH)
                    // its half-extents must satisfy halfU/halfV == aspect,
                    // capped at 0.5 so no sample leaves the image. A taller
                    // frame (18x25 micro-button, aspect<1) crops the width;
                    // a wider one crops the height. Both stay inside [0,1].
                    const float aspect = rectW / rectH;
                    const float halfU = aspect > 1.0f ? 0.5f : 0.5f * aspect;
                    const float halfV = aspect > 1.0f ? 0.5f / aspect : 0.5f;
                    uv0 = ImVec2(0.5f - halfU, 0.5f - halfV);
                    uv1 = ImVec2(0.5f + halfU, 0.5f + halfV);
                }
            }
            const bool liveDesaturated = live && w->desaturated;
            const bool livePremultiplied = live && !w->blendAdd;
            const bool customPipeline = (vkCtx_ != nullptr) && (livePremultiplied || liveDesaturated || w->blendAdd);
            if (customPipeline) {
                if (livePremultiplied) {
                    dl->AddCallback(liveDesaturated ? +[](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            context->getImGuiPremultipliedPipeline(state->PipelineLayout, true));
                    } : +[](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            context->getImGuiPremultipliedPipeline(state->PipelineLayout, false));
                    }, vkCtx_);
                } else if (liveDesaturated) {
                    dl->AddCallback(+[](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                            context->getImGuiDesaturatedPipeline(state->PipelineLayout, true));
                    }, vkCtx_);
                } else {
                    dl->AddCallback([](const ImDrawList*, const ImDrawCmd* cmd) {
                        auto* state = static_cast<ImGui_ImplVulkan_RenderState*>(
                            ImGui::GetPlatformIO().Renderer_RenderState);
                        assert(state);
                        auto* context = static_cast<rendering::VkContext*>(cmd->UserCallbackData);
                        vkCmdBindPipeline(state->CommandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                          context->getImGuiAdditivePipeline(state->PipelineLayout));
                    }, vkCtx_);
                }
            }
            if (!live && w->texCoordRotated) {
                // A UV per corner, so the art can sit in the frame at any
                // angle. WoW's order is upper-left, lower-left, upper-right,
                // lower-right; the quad wants them going round the rect.
                const float* q = w->texCoordQuad;
                const ImVec2 corners[4] = {ImVec2(x0, y0), ImVec2(x1, y0),
                                           ImVec2(x1, y1), ImVec2(x0, y1)};
                const ImVec2 uvs[4] = {ImVec2(q[0], q[1]),   // upper-left
                                       ImVec2(q[4], q[5]),   // upper-right
                                       ImVec2(q[6], q[7]),   // lower-right
                                       ImVec2(q[2], q[3])};  // lower-left
                addImageQuadColors(dl, reinterpret_cast<ImTextureID>(tex), corners, uvs,
                                   cornerColors(*w, w->effAlpha));
            } else if (((live && w->isUnitPortrait) || (!live && w->isCircularPortrait)) &&
                       std::fabs((x1 - x0) - (y1 - y0)) <= 0.02f * (x1 - x0)) {
                // A face, drawn as the disc the interface expects.
                //
                // Every portrait the interface draws is a circular image whose
                // corners are transparent, and the art around one is cut to
                // cover a circle and no more. A live render is a square, so
                // its corners land wherever that art is thin - the target
                // frame's lower left, where a corner of the model sat outside
                // the ring. Masked here rather than in the render, because the
                // same picture is drawn into square frames too: the character
                // sheet's paper doll and the inspect window are the same
                // model, and those are not circles.
                constexpr int kSegments = 48;
                const ImVec2 centre((x0 + x1) * 0.5f, (y0 + y1) * 0.5f);
                const float rx = (x1 - x0) * 0.5f;
                const float ry = (y1 - y0) * 0.5f;
                const ImU32 col = packColor(w->color, w->effAlpha);
                dl->PushTextureID(reinterpret_cast<ImTextureID>(tex));
                dl->PrimReserve(kSegments * 3, kSegments + 1);
                const unsigned int base = dl->_VtxCurrentIdx;
                dl->PrimWriteVtx(centre,
                                 ImVec2((uv0.x + uv1.x) * 0.5f, (uv0.y + uv1.y) * 0.5f),
                                 col);
                for (int i = 0; i < kSegments; ++i) {
                    const float a = static_cast<float>(i) / kSegments * 6.2831853f;
                    const float cs = std::cos(a);
                    const float sn = std::sin(a);
                    dl->PrimWriteVtx(
                        ImVec2(centre.x + cs * rx, centre.y + sn * ry),
                        ImVec2(uv0.x + (0.5f + 0.5f * cs) * (uv1.x - uv0.x),
                               uv0.y + (0.5f + 0.5f * sn) * (uv1.y - uv0.y)),
                        col);
                }
                for (int i = 0; i < kSegments; ++i) {
                    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base));
                    dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + 1 + i));
                    dl->PrimWriteIdx(
                        static_cast<ImDrawIdx>(base + 1 + ((i + 1) % kSegments)));
                }
                dl->PopTextureID();
            } else {
                const ImVec2 corners[4] = {ImVec2(x0, y0), ImVec2(x1, y0),
                                           ImVec2(x1, y1), ImVec2(x0, y1)};
                const ImVec2 uvs[4] = {uv0, ImVec2(uv1.x, uv0.y), uv1, ImVec2(uv0.x, uv1.y)};
                addImageQuadColors(dl, reinterpret_cast<ImTextureID>(tex), corners, uvs,
                                   cornerColors(*w, w->effAlpha));
            }
            if (customPipeline) dl->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
        } else if (w->kind == WidgetKind::FontString) {
            // Font objects carry a height, and honouring it is most of what
            // makes a label look right - a heading and a footnote are the same
            // words at different sizes. The atlas holds one face, so this scales
            // it rather than swapping fonts; loading FRIZQT__ properly needs an
            // atlas rebuild, which cannot happen while a frame is being built.
            ImFont* font = interfaceFace(w->fontFace);
            // The interface's own default, not the client's: ImGui draws with
            // whatever was added first, and that is deliberately the built-in
            // face so this client's panels are left alone.
            if (!font) font = interfaceFace("frizqt__");
            if (!font) font = ImGui::GetFont();
            const float size = interfaceFontSize(w->fontHeight, ws) * ws;
            // A label whose width came from its own text has nothing to wrap
            // to; one given a width by its XML or by two anchors wraps inside
            // it. Nothing wrapped before, so every label of the second kind
            // drew one line straight out of its own frame.
            // Wider than one glyph, not merely positive. A label whose rect
            // has not been laid out yet reports a box a fraction of a pixel
            // wide, and wrapping to that puts one word on every line and makes
            // the label a hundred lines tall - worse than the overflow this
            // exists to stop.
            const float boxWidth = x1 - x0;
            // A region one line tall cannot show two. Wrapping there does not
            // fit the text, it spills it over whatever is drawn beneath - and
            // in a list of fixed-height rows that is the next row.
            //
            // The quest log is the case. QuestLogTitleButton_Resize measures the
            // title, works out how much of it would overrun the (Complete) tag,
            // and calls SetWidth with the room that is actually left. That is a
            // request to CUT the title there, not to reflow it: the row is 16
            // tall and the font string declares 10, one line. Reflowing put the
            // tail of every long quest name - and of any zone header wider than
            // its box - on top of the row below it.
            //
            // Measured in pixels on both sides. rectH is in the interface's own
            // units and `size` is already scaled, so comparing the two directly
            // would read as one line or many purely by the window's size.
            const float boxHeightPx = y1 - y0;
            const bool fitsOneLineOnly = (boxHeightPx > 0.0f && boxHeightPx < size * 1.8f);
            const float wrapW =
                (!w->autoSized && w->wordWrap && !fitsOneLineOnly && boxWidth > size)
                ? boxWidth : 0.0f;
            // Held to its box when the box is what decides its width. A string
            // sized from its own text has no box to be held to and is left
            // alone; one given a width has been told how much room it gets, so
            // the part that does not fit is cut rather than drawn over the tag
            // sitting beside it.
            //
            // Across only, never down: a font string's declared height is the
            // line it sits on rather than a box drawn around the glyphs - the
            // quest log's is 10 for a 12-point line - so clipping vertically to
            // it would shave the descenders off every label in the interface.
            const bool clipToBox = !w->autoSized && boxWidth > 0.0f;
            if (clipToBox) {
                dl->PushClipRect(ImVec2(x0, y0 - size), ImVec2(x1, y1 + size), true);
            }
            struct ClipPop {
                ImDrawList* dl; bool on;
                ~ClipPop() { if (on) dl->PopClipRect(); }
            } clipPop{.dl = dl, .on = clipToBox};
            // Measured stripped, which is how the sizing pass measured it.
            //
            // sizeFontStringWidget measures strippedText, and that measurement is
            // what this label's rect came from. Measuring the raw string here
            // counts the markup as glyphs, so the extent came back wider than
            // the box by however long the escapes were - and the justify below
            // divides that difference in half and moves the text by it. A
            // centred label therefore drew to the *left* of its own rect, by
            // half the width of characters that are never drawn at all.
            //
            // "|cff20ff20Available|r" is twelve characters of colour code
            // around nine of word, and the trainer's filter menu is the one
            // place in the interface whose dropdown entries carry them: its
            // three rows drew a good way left of where they were placed, over
            // the ticks sitting in the gutter at each row's left edge, while
            // every plain label in every other dropdown sat correctly. The
            // anchors were right the whole time, which is why reading them
            // back said nothing was wrong.
            //
            // The glyphs themselves were never in question - drawMarkupText
            // parses the runs and draws only the visible ones, in their
            // colours. It was the width the placement is computed from.
            const std::string measured = strippedText(w->text);
            // Laid out as the draw lays it out (drawMarkupText): native pens
            // on the whole pixel height, rows that height apart plus the
            // string's spacing. Counted even when nothing wraps: |n is a line
            // break at any width, so a label with one in it is two lines tall
            // whether or not it is also being broken to fit.
            const int pixelHeight = interfacePixelHeight(w->fontHeight, ws);
            const int outlinePx = outlinePixelsForFlag(w->fontOutline);
            const NativeTextMeasure measure = interfaceTextMeasure(font, pixelHeight, outlinePx);
            assert(measure.face && "interface text is drawn in a registered interface face");
            const float linePx = static_cast<float>(pixelHeight + spacingPixels(w->lineSpacing, ws));
            const auto textureWidth = [&](const WrapRun& run) {
                return nativeTextureWidth(run, pixelHeight, ws);
            };
            // A shadow to the right widens the string and narrows its wrap
            // (shadowPixels).
            const float shadowPx = static_cast<float>(shadowPixels(w->hasShadow ? w->shadowX : 0.0f, ws));
            // A FontString with an explicit height (not autoSized and not a
            // wrapsToWidth unbounded paragraph) clamps to the lines that fit
            // in its box and ellipsizes overflow on the final line, matching
            // native 2.4.3 (e.g. LootButtonTemplate 93x38, MerchantItemName 100x30).
            const bool boundedHeight = !w->autoSized && !w->wrapsToWidth && boxHeightPx > 0.0f;
            const size_t maxLines = (boundedHeight && wrapW > 0.0f)
                ? maxLinesForHeight(boxHeightPx, static_cast<float>(pixelHeight), linePx)
                : 0u;
            const bool ellipsizeOverflow = clipToBox && wrapW > 0.0f;
            const auto rows = wrapTextNative(parseMarkup(w->text), wrapW > 0.0f ? wrapW - shadowPx : 0.0f,
                                             w->nonSpaceWrap, measure,
                                             textureWidth, 0.0f, maxLines, ellipsizeOverflow);
            w->wrappedLines = static_cast<int>(rows.size());
            ImVec2 extent(0.0f, rows.empty() ? 0.0f
                                             : static_cast<float>(rows.size()) * linePx -
                                                   static_cast<float>(spacingPixels(w->lineSpacing, ws)));
            for (const auto& row : rows) extent.x = std::max(extent.x, row.width + shadowPx);
            if (wrapW > 0.0f) extent.x = wrapW;
            // Against the box in pixels, not in interface units. rectW and
            // rectH are the widget's own units and extent comes back from a
            // font already scaled by s, so centring on the raw rect placed a
            // label off by half the difference between the two - around half
            // the box's width at this scale, which is most of the way out of it.
            // A held button moves its label. The offset is declared on the
            // button, and this is the label, so it comes from the parent - and
            // only while that parent is the frame being held.
            float pushX = 0.0f, pushY = 0.0f;
            if (const uint32_t held = tree.pressedWidget(); held != 0) {
                if (const Widget* owner = tree.peek(w->parent)) {
                    if (owner->id == held &&
                        (owner->pushedTextOffsetX != 0.0f ||
                         owner->pushedTextOffsetY != 0.0f)) {
                        pushX = owner->pushedTextOffsetX * s;
                        // Down the screen for a negative y, as with the shadow:
                        // the interface counts y upward and this draws downward.
                        pushY = -owner->pushedTextOffsetY * s;
                    }
                }
            }
            const float boxW = x1 - x0, boxH = y1 - y0;
            // Too long, on one line, for the box it was given: cut at the end
            // with "...", as WoW does, and set from the box's left edge
            // whatever the justification. Justified as it was, a right-aligned
            // label started out past the left of its box and lost its first
            // characters to the clip - the video options' resolution read
            // "920x1080 (Wide)", 90 units of text in an 85-unit box.
            //
            // Plain text only. A label with markup keeps its runs and is only
            // moved, so it still loses its end rather than its start.
            const bool overflows = clipToBox && wrapW <= 0.0f && extent.x > boxW + 0.5f;
            std::string fitted;
            if (overflows && font && measured == w->text &&
                w->text.find('\n') == std::string::npos) {
                fitted = fitWithEllipsis(w->text, boxW, [&](const std::string& piece) {
                    return static_cast<float>(measure.width(piece)) + shadowPx;
                });
            }
            const std::string& shown = fitted.empty() ? w->text : fitted;
            // Each line justified in the box by 2.4.3's rule (placeTextLine);
            // one cut to fit is set from the box's left edge. A label sized by
            // its own text has its box for a width.
            const char* justify = overflows ? "LEFT" : w->justifyH.c_str();
            const float tx = x0 + pushX;
            float ty = y0 + (boxH - extent.y) * 0.5f;
            if (w->justifyV == "TOP")         ty = y0;
            else if (w->justifyV == "BOTTOM") ty = y1 - extent.y;
            ty += pushY;
            // Single-pass RGBA32 outlined font avoids dark interior overdraw when
            // fading outlined numbers (e.g. PlayerHitIndicator); 8-pass stamp remains
            // only if no outlined atlas variant was registered.
            ImFont* outFont = (outlinePx > 0) ? interfaceOutlinedFace(font, outlinePx) : nullptr;
            if (outlinePx > 0 && !outFont) {
                const uint32_t shadow = IM_COL32(0, 0, 0,
                    static_cast<int>(std::clamp(w->effAlpha, 0.0f, 1.0f) * 255.0f));
                const int maxRing = (outlinePx >= 2 && pixelHeight >= 16) ? 2 : 1;
                for (int r = maxRing; r >= 1; --r) {
                    const float d = static_cast<float>(r);
                    const ImVec2 around[8] = {
                        {-d, 0}, {d, 0}, {0, -d}, {0, d},
                        {-d, -d}, {d, -d}, {-d, d}, {d, d},
                    };
                    for (const ImVec2& o : around) {
                        drawMarkupText(dl, font, size, ws, ImVec2(tx + o.x, ty + o.y),
                                       shadow, w->effAlpha, shown, wrapW,
                                       w->nonSpaceWrap, justify, true, nullptr, 0,
                                       w->alphaGradientStart, w->alphaGradientLength, 0.0f, linePx,
                                       shadowPx, boxW, outlinePx, true, maxLines, ellipsizeOverflow);
                    }
                }
            }
            // The shadow sits under the text and over any fallback outline: a single
            // copy offset by whole pixels (the interface's units, rounded), so
            // it keeps its distance from the glyphs wherever the box lands.
            if (w->hasShadow) {
                float sc[4] = {w->shadowColor[0], w->shadowColor[1],
                               w->shadowColor[2], w->shadowColor[3]};
                const float sx = std::round(w->shadowX * ws);
                const float sy = std::round(-w->shadowY * ws);
                drawMarkupText(dl, font, size, ws, ImVec2(tx + sx, ty + sy),
                               packColor(sc, w->effAlpha * w->shadowColor[3]),
                               w->effAlpha, shown, wrapW, w->nonSpaceWrap,
                               justify, true, nullptr, 0,
                               w->alphaGradientStart, w->alphaGradientLength, 0.0f, linePx,
                               shadowPx, boxW, outlinePx, true, maxLines, ellipsizeOverflow);
            }
            // A button's label takes its colour from the button's state. The
            // colour lives on the parent because that is where the template
            // declares it; only the colour changes, never the size, or a label
            // would jump about as the cursor crossed it.
            const float* textColor = w->color;
            if (const Widget* owner = tree.peek(w->parent)) {
                if (!owner->enabled && owner->hasDisabledColor) {
                    textColor = owner->disabledColor;
                } else if (owner->enabled && owner->hasHighlightColor &&
                           (owner->id == tree.hoveredWidget() || owner->highlightLocked)) {
                    // LockHighlight holds the highlight state, label included:
                    // the quest log's selected row reads white like a hovered
                    // one (2.4.3), not in the colour SetTextColor gave it.
                    textColor = owner->highlightColor;
                }
            }
            drawMarkupText(dl, outFont ? outFont : font, size, ws, ImVec2(tx, ty),
                           packColor(textColor, w->effAlpha), w->effAlpha, shown,
                           wrapW, w->nonSpaceWrap, justify, false,
                           &tree, w->id, w->alphaGradientStart, w->alphaGradientLength, 0.0f, linePx,
                           shadowPx, boxW, outlinePx, true, maxLines, ellipsizeOverflow);
        }
    }
}

} // namespace ui
} // namespace wowee
