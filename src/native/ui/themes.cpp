#include "ui/themes.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>

namespace remix::ui::theme {
  namespace {
    constexpr ImVec4 none = ImVec4(0, 0, 0, 0);

    ImVec4 mix(ImVec4 a, ImVec4 b, float t) {
      return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
    }
    ImVec4 shift(ImVec4 c, float amount) {
      const auto channel = [&](float v) { return std::clamp(v + amount, 0.f, 1.f); };
      return ImVec4(channel(c.x), channel(c.y), channel(c.z), c.w);
    }

    // The colors a theme is made from; complete() fills in the rest.
    struct Base {
      ImVec4 text, textDim, textSelected;
      ImVec4 region, panel, subpanel, tab, tabHover;
      ImVec4 accent, accentHover, line;
      ImVec4 field, fieldHover, fieldActive;
      ImVec4 menu, menuHover, popup, input, inputHover, title, outline;
      ImVec4 scrollActive, cursor, link, plotLines;
      ImVec4 tint; // white on dark themes, black on light ones: laid over in small amounts
    };

    void applyAccent(Palette &c, ImVec4 accent, ImVec4 hover, ImVec4 line) {
      c.accent = c.buttonActive = c.rowActive = c.histogram = accent;
      c.accentHover = hover;
      c.line = c.dropTarget = line;
      c.row = withAlpha(accent, .5f);
      c.rowHover = c.gripHover = withAlpha(accent, .7f);
      c.textSelection = withAlpha(accent, .8f);
    }

    Palette complete(const Base &b) {
      Palette c;
      c.text = b.text;
      c.textDim = b.textDim;
      c.textSelected = c.sliderText = c.mark = b.textSelected;
      c.region = c.tabSelected = b.region;
      c.panel = c.tableHeader = c.tableBorderLight = b.panel;
      c.subpanel = b.subpanel;
      c.panelHover = c.tableRowAlt = withAlpha(b.tint, .04f);
      c.tab = b.tab;
      c.tabHover = b.tabHover;
      applyAccent(c, b.accent, b.accentHover, b.line);
      c.sliderEdge = withAlpha(b.line, 0);
      c.field = c.button = c.scroll = b.field;
      c.fieldHover = c.buttonHover = c.scrollHover = b.fieldHover;
      c.fieldActive = b.fieldActive;
      c.menu = b.menu;
      c.menuHover = b.menuHover;
      c.popup = b.popup;
      c.input = c.inputActive = b.input;
      c.inputHover = b.inputHover;
      c.outline = b.outline;
      c.separator = withAlpha(b.text, .15f);
      c.title = c.tableBorder = b.title;
      c.titleCollapsed = withAlpha(b.title, .8f);
      c.scrollTrack = none;
      c.scrollActive = b.scrollActive;
      c.checkedBox = ImVec4(.225f, .485f, .805f, .449f);
      c.grip = withAlpha(b.tint, .1f);
      c.cursor = b.cursor;
      c.link = b.link;
      c.plotLines = b.plotLines;
      c.plotLinesHover = ImVec4(1, .43f, .35f, 1);
      c.histogramHover = ImVec4(1, .6f, 0, 1);
      c.treeLines = ImVec4(.43f, .43f, .5f, .5f);
      c.unsaved = b.tint;
      c.windowingHighlight = withAlpha(b.tint, .7f);
      c.windowingDim = ImVec4(.8f, .8f, .8f, .2f);
      c.modalDim = ImVec4(0, 0, 0, .35f);

      c.error = ImVec4(1, .55f, .4f, 1);
      c.warning = ImVec4(1, .65f, .45f, 1);
      c.caution = ImVec4(1, .65f, .25f, 1);
      c.notice = ImVec4(.7f, .85f, 1, 1);
      c.status = ImVec4(.65f, .72f, .8f, 1);
      c.danger = ImVec4(.75f, .18f, .18f, 1);
      c.dangerHover = ImVec4(.9f, .25f, .25f, 1);

      c.editTarget = ImVec4(.35f, .88f, 1, 1);
      c.editing = ImVec4(.45f, .9f, 1, 1);
      c.editedMod = ImVec4(1, .82f, .35f, 1);
      c.edited = ImVec4(1, .8f, .35f, 1);
      c.noMod = ImVec4(1, .75f, .35f, 1);
      c.card = ImVec4(.11f, .15f, .2f, .95f);
      c.cardBorder = ImVec4(.25f, .82f, 1, .85f);
      c.thumb = ImVec4(.12f, .12f, .14f, .7f);
      c.thumbHover = ImVec4(.25f, .25f, .3f, .9f);
      c.thumbImage = ImVec4(.15f, .15f, .18f, 1);
      c.thumbSelected = ImVec4(.16f, .58f, .82f, .95f);
      c.thumbSelectedHover = c.layerHover = ImVec4(.25f, .72f, .95f, 1);
      c.thumbEdited = ImVec4(.62f, .44f, .12f, .85f);
      c.thumbEditedHover = ImVec4(.78f, .56f, .18f, 1);
      c.layer = ImVec4(.18f, .62f, .85f, 1);
      c.selectedMark = rgb(0xffe840);
      c.selectedBadge = rgb(0x38280b, 230.f / 255);
      c.selectedBadgeText = rgb(0xfff080);
      c.editedMark = rgb(0xffb840, 224.f / 255);
      c.editedBadge = rgb(0x082438, 224.f / 255);
      c.editedBadgeText = rgb(0xffd060);

      c.graph = rgb(0x141414);
      c.graphFrame = rgb(0x464646);
      c.graphGrid = rgb(0x323232);
      c.graphLabel = rgb(0xa0a0a0);
      c.graphNote = rgb(0xc8c8c8);
      c.graphHover = rgb(0xffffff, 90.f / 255);
      c.graphStart = rgb(0xffffff, 120.f / 255);
      c.graphTotal = rgb(0xffffff);
      c.graphPresent = rgb(0x787878);
      // Okabe-Ito: distinct for color blind readers too.
      const unsigned stages[] = {0x969696, 0x56b4e9, 0xe69f00, 0xf0e442, 0xcc79a7, 0x009e73, 0xd55e00};
      for (size_t i = 0; i < std::size(stages); ++i)
        c.stages[i] = rgb(stages[i]);

      c.pick = rgb(0xffe840, 224.f / 255);
      c.pickSelected = rgb(0xffe000);
      c.pickOther = rgb(0xffffff, .8f);
      c.pickShadow = rgb(0x000000, 160.f / 255);
      c.pickEdge = rgb(0x000000, .8f);
      c.pathLine = rgb(0xffffff, 220.f / 255);
      c.pathLit = rgb(0x3ce65a, 200.f / 255);
      c.pathBlocked = rgb(0xf03c3c, 200.f / 255);
      c.pathLight = rgb(0xffdc28);
      return c;
    }

    // Blue on neutral greys: the panel's look since before it had themes.
    Theme openRemix() {
      Theme t{"openremix", "OpenRemix", "Grey with a blue accent, OpenRemix's own look.", {}, {}, false};
      t.colors = complete({.text = rgb(0xe6e6e6),
                           .textDim = rgb(0x999999),
                           .textSelected = rgb(0xffffff),
                           .region = rgb(0x303030),
                           .panel = rgb(0x3d3d3d),
                           .subpanel = rgb(0x464646),
                           .tab = rgb(0x232323),
                           .tabHover = rgb(0x3d3d3d),
                           .accent = rgb(0x4772b3),
                           .accentHover = mix(rgb(0x4772b3), rgb(0xffffff), .12f),
                           .line = rgb(0x4772b3),
                           .field = rgb(0x545454),
                           .fieldHover = rgb(0x656565),
                           .fieldActive = rgb(0x222222),
                           .menu = rgb(0x282828),
                           .menuHover = rgb(0x333333),
                           .popup = rgb(0x181818),
                           .input = rgb(0x1d1d1d),
                           .inputHover = rgb(0x262626),
                           .title = rgb(0x1d1d1d),
                           .outline = rgb(0x262626),
                           .scrollActive = rgb(0x7a7a7a),
                           .cursor = rgb(0x71a8ff),
                           .link = rgb(0x6fa9e6),
                           .plotLines = rgb(0xcccccc),
                           .tint = rgb(0xffffff)});
      return t;
    }

    // Remix Plus's plum, rose and cream: the color values of ImGUI::setRemixPlusStyle and the sizes
    // of ImGUI::setToolkitStyle (dxvk_imgui.cpp of RemixPlus/remix-plus). Its dimmed text is
    // lighter here: OpenRemix shows it on lighter sections.
    Theme remixPlus() {
      constexpr ImVec4 cream(.980f, .953f, .925f, 1), rose(.957f, .729f, .816f, 1), roseLight(1, .835f, .894f, 1),
          roseDim(.725f, .518f, .604f, 1), roseDeep(.478f, .267f, .400f, 1), roseDark(.361f, .200f, .310f, 1),
          plumBlack(.071f, .047f, .078f, 1), plum(.110f, .075f, .125f, 1), plumFrame(.251f, .165f, .275f, 1),
          plumField(.345f, .235f, .373f, 1), plumHover(.431f, .290f, .459f, 1), plumLine(.290f, .200f, .282f, 1),
          frameLine(.765f, .635f, .761f, 1);
      Theme t{"remixplus", "Remix Plus", "Plum, rose and cream, after Remix Plus's menu.", {}, {}};
      auto &c = t.colors = complete({.text = cream,
                                     .textDim = rgb(0xb9a3b2),
                                     .textSelected = cream,
                                     .region = plumBlack,
                                     .panel = plum,
                                     .subpanel = plumFrame,
                                     .tab = plum,
                                     .tabHover = roseDark,
                                     .accent = roseDeep,
                                     .accentHover = rgb(0x8a4d73),
                                     .line = rose,
                                     .field = plumField,
                                     .fieldHover = plumHover,
                                     .fieldActive = roseDark,
                                     .menu = plumField,
                                     .menuHover = plumHover,
                                     .popup = plum,
                                     .input = plumField,
                                     .inputHover = plumHover,
                                     .title = plumBlack,
                                     .outline = frameLine,
                                     .scrollActive = roseDim,
                                     .cursor = rose,
                                     .link = rose,
                                     .plotLines = roseDim,
                                     .tint = cream});
      c.tabSelected = roseDeep;
      c.sliderEdge = rose;
      c.inputActive = roseDeep;
      c.button = plumFrame;
      c.buttonHover = roseDeep;
      c.buttonActive = roseDark;
      c.row = plumFrame;
      c.rowHover = roseDeep;
      c.rowActive = roseDark;
      c.separator = c.tableBorder = plumLine;
      c.tableHeader = plumFrame;
      c.tableBorderLight = withAlpha(plumLine, .54f);
      c.tableRowAlt = withAlpha(plumFrame, .5f);
      c.titleCollapsed = withAlpha(plum, .98f);
      c.scrollTrack = ImVec4(0, 0, 0, .24f);
      c.scroll = plumLine;
      c.scrollHover = roseDeep;
      c.mark = roseLight;
      c.checkedBox = roseDeep;
      c.grip = withAlpha(plumLine, .6f);
      c.gripHover = roseDim;
      c.plotLinesHover = c.histogramHover = rose;
      c.modalDim = withAlpha(plumBlack, .6f);
      c.error = rgb(0xff9b85);
      c.danger = rgb(0xa82828);
      c.dangerHover = rgb(0xc42c2c);
      c.notice = c.editTarget = c.editing = roseLight;
      c.status = rgb(0xe8dee2);
      c.card = plumFrame;
      c.cardBorder = rose;
      c.thumbSelected = c.layer = roseDeep;
      c.thumbSelectedHover = c.layerHover = rgb(0x8a4d73);
      c.thumb = withAlpha(plumFrame, .7f);
      c.thumbHover = plumHover;
      c.thumbImage = plum;
      c.thumbEdited = rgb(0x6e4a18);
      c.thumbEditedHover = rgb(0x80581e);
      c.graph = plumBlack;
      c.graphFrame = plumLine;
      c.graphGrid = plumFrame;
      c.graphLabel = rgb(0xb9a3b2);
      c.graphNote = rgb(0xe8dee2);
      c.graphTotal = cream;
      t.metrics = {.rounding = 3,
                   .scrollbarRounding = 2,
                   .popupRounding = 2,
                   .tabRounding = 2,
                   .frameBorder = 1,
                   .popupBorder = 1,
                   .childBorder = 1,
                   .windowPadding = ImVec2(8, 10),
                   .framePadding = ImVec2(5, 4),
                   .itemSpacing = ImVec2(6, 5),
                   .itemInnerSpacing = ImVec2(4, 4),
                   .cellPadding = ImVec2(5, 4),
                   .indent = 10,
                   .scrollbar = 15,
                   .cornerAlpha = .85f};
      return t;
    }

    // Near-black, without a color cast, flat and rounder.
    Theme graphite() {
      Theme t{"graphite", "Graphite", "Near black and neutral, with a teal accent.", {}, {}};
      auto &c = t.colors = complete({.text = rgb(0xececec),
                                     .textDim = rgb(0xa2a2a2),
                                     .textSelected = rgb(0xffffff),
                                     .region = rgb(0x121314),
                                     .panel = rgb(0x1c1e1f),
                                     .subpanel = rgb(0x282b2c),
                                     .tab = rgb(0x1c1e1f),
                                     .tabHover = rgb(0x303436),
                                     .accent = rgb(0x1b7772),
                                     .accentHover = rgb(0x1e807b),
                                     .line = rgb(0x45c4bb),
                                     .field = rgb(0x363a3c),
                                     .fieldHover = rgb(0x44494b),
                                     .fieldActive = rgb(0x0b0c0c),
                                     .menu = rgb(0x2a2d2f),
                                     .menuHover = rgb(0x383c3e),
                                     .popup = rgb(0x17191a),
                                     .input = rgb(0x0b0c0c),
                                     .inputHover = rgb(0x161819),
                                     .title = rgb(0x0b0c0c),
                                     .outline = rgb(0x3b4042),
                                     .scrollActive = rgb(0x6b7274),
                                     .cursor = rgb(0x45c4bb),
                                     .link = rgb(0x5fd0c8),
                                     .plotLines = rgb(0x45c4bb),
                                     .tint = rgb(0xffffff)});
      c.tabSelected = rgb(0x363a3c);
      c.sliderEdge = c.line;
      c.checkedBox = c.accent;
      c.danger = rgb(0xa82828);
      c.dangerHover = rgb(0xc42c2c);
      c.thumbSelected = c.layer = rgb(0x17655f);
      c.thumbSelectedHover = c.layerHover = c.accent;
      c.thumbEdited = rgb(0x6b4c14);
      c.thumbEditedHover = rgb(0x7a5818);
      c.card = rgb(0x202526);
      c.cardBorder = withAlpha(c.line, .85f);
      c.graph = rgb(0x0b0c0c);
      t.metrics.rounding = t.metrics.popupRounding = t.metrics.tabRounding = 6;
      t.metrics.framePadding = ImVec2(7, 4);
      t.metrics.itemSpacing = ImVec2(8, 3);
      t.metrics.cornerAlpha = .85f;
      return t;
    }

    // Dark text on light grey and white. The fills under text are pale, the lines strong.
    Theme light() {
      Theme t{"light", "Light", "Dark text on white, for bright rooms.", {}, {}};
      auto &c = t.colors = complete({.text = rgb(0x1b1d20),
                                     .textDim = rgb(0x62676e),
                                     .textSelected = rgb(0x0b1a2b),
                                     .region = rgb(0xe3e5e8),
                                     .panel = rgb(0xf7f8f9),
                                     .subpanel = rgb(0xe6e9ec),
                                     .tab = rgb(0xd0d4d9),
                                     .tabHover = rgb(0xdde1e6),
                                     .accent = rgb(0x8dbcf0),
                                     .accentHover = rgb(0x9dc7f5),
                                     .line = rgb(0x1f66b8),
                                     .field = rgb(0xd5d9de),
                                     .fieldHover = rgb(0xc8cdd4),
                                     .fieldActive = rgb(0xffffff),
                                     .menu = rgb(0xffffff),
                                     .menuHover = rgb(0xeef1f4),
                                     .popup = rgb(0xffffff),
                                     .input = rgb(0xffffff),
                                     .inputHover = rgb(0xf1f4f7),
                                     .title = rgb(0xc3c8cf),
                                     .outline = rgb(0x9aa1aa),
                                     .scrollActive = rgb(0x7d848d),
                                     .cursor = rgb(0x1f66b8),
                                     .link = rgb(0x1a5aa6),
                                     .plotLines = rgb(0x1f66b8),
                                     .tint = rgb(0x000000)});
      c.tabSelected = rgb(0xf7f8f9);
      c.sliderEdge = c.line;
      c.scroll = rgb(0xb3b9c1);
      c.scrollHover = rgb(0x989fa8);
      c.separator = withAlpha(c.text, .2f);
      c.checkedBox = c.accent;
      c.plotLinesHover = c.histogramHover = rgb(0xb04a00);
      c.treeLines = rgb(0x9aa1aa);
      c.windowingDim = ImVec4(.2f, .2f, .2f, .2f);
      c.error = rgb(0xb3261e);
      c.warning = rgb(0x9a3d00);
      c.caution = rgb(0x8a4b00);
      c.notice = rgb(0x1a5aa6);
      c.status = rgb(0x46586b);
      c.danger = rgb(0xf0a29c);
      c.dangerHover = rgb(0xf5b5b0);
      c.editTarget = c.editing = rgb(0x0a5f80);
      c.editedMod = c.edited = c.noMod = rgb(0x7d4e00);
      c.card = rgb(0xe4eef8);
      c.cardBorder = c.line;
      c.thumb = rgb(0xd5d9de);
      c.thumbHover = rgb(0xc0c6ce);
      c.thumbImage = rgb(0xc3c8cf);
      c.thumbSelected = c.layer = c.accent;
      c.thumbSelectedHover = c.layerHover = c.accentHover;
      c.thumbEdited = rgb(0xf0c77a);
      c.thumbEditedHover = rgb(0xf5d28f);
      c.selectedMark = c.line;
      c.selectedBadge = rgb(0xffffff, .92f);
      c.selectedBadgeText = rgb(0x1a5aa6);
      c.editedMark = rgb(0xa86400);
      c.editedBadge = rgb(0xffffff, .92f);
      c.editedBadgeText = rgb(0x7d4e00);
      c.graph = rgb(0xffffff);
      c.graphFrame = rgb(0x9aa1aa);
      c.graphGrid = rgb(0xdde1e6);
      c.graphLabel = rgb(0x5b6068);
      c.graphNote = rgb(0x3a3e44);
      c.graphHover = rgb(0x000000, .45f);
      c.graphStart = rgb(0x000000, .55f);
      c.graphTotal = rgb(0x1b1d20);
      c.graphPresent = rgb(0x757b83);
      // The same hues, darker: a yellow line cannot be seen on white.
      const unsigned stages[] = {0x757b83, 0x1f7fc0, 0xb87800, 0x857a00, 0xb0508a, 0x00825e, 0xc04f00};
      for (size_t i = 0; i < std::size(stages); ++i)
        c.stages[i] = rgb(stages[i]);
      t.metrics.frameBorder = 1;
      t.metrics.childBorder = 1;
      t.metrics.framePadding = ImVec2(6, 4);
      t.metrics.itemSpacing = ImVec2(8, 3);
      t.metrics.disabledAlpha = .62f;
      t.metrics.cornerAlpha = .88f;
      return t;
    }

    // White on black with outlined fields; nothing told by a shade of grey alone.
    Theme contrastTheme() {
      Theme t{"contrast", "High contrast", "White and yellow on black, everything outlined.", {}, {}};
      auto &c = t.colors = complete({.text = rgb(0xffffff),
                                     .textDim = rgb(0xc8c8c8),
                                     .textSelected = rgb(0xffffff),
                                     .region = rgb(0x000000),
                                     .panel = rgb(0x0c0c0c),
                                     .subpanel = rgb(0x222222),
                                     .tab = rgb(0x000000),
                                     .tabHover = rgb(0x333333),
                                     .accent = rgb(0x0046b8),
                                     .accentHover = rgb(0x0051d0),
                                     .line = rgb(0xffe100),
                                     .field = rgb(0x000000),
                                     .fieldHover = rgb(0x333333),
                                     .fieldActive = rgb(0x000000),
                                     .menu = rgb(0x000000),
                                     .menuHover = rgb(0x333333),
                                     .popup = rgb(0x000000),
                                     .input = rgb(0x000000),
                                     .inputHover = rgb(0x222222),
                                     .title = rgb(0x000000),
                                     .outline = rgb(0xffffff),
                                     .scrollActive = rgb(0xffe100),
                                     .cursor = rgb(0xffe100),
                                     .link = rgb(0x7fc4ff),
                                     .plotLines = rgb(0xffffff),
                                     .tint = rgb(0xffffff)});
      c.tabSelected = rgb(0x0046b8);
      c.panelHover = withAlpha(c.unsaved, .16f);
      c.sliderEdge = c.line;
      c.row = rgb(0x0046b8);
      c.rowHover = rgb(0x0051d0);
      c.separator = rgb(0xffffff, .6f);
      c.scroll = rgb(0xaaaaaa);
      c.scrollHover = rgb(0xffffff);
      c.checkedBox = c.accent;
      c.mark = c.line;
      c.tableBorder = c.tableBorderLight = rgb(0x888888);
      c.tableRowAlt = withAlpha(c.unsaved, .1f);
      c.error = rgb(0xff9d8c);
      c.warning = c.caution = rgb(0xffb870);
      c.notice = c.status = rgb(0xd5e8ff);
      c.danger = rgb(0xa80000);
      c.dangerHover = rgb(0xc00000);
      c.card = rgb(0x000000);
      c.cardBorder = c.line;
      c.thumb = rgb(0x000000);
      c.thumbHover = rgb(0x333333);
      c.thumbSelected = c.layer = c.accent;
      c.thumbSelectedHover = c.layerHover = c.accentHover;
      c.thumbEdited = rgb(0x6b4300);
      c.thumbEditedHover = rgb(0x7a4d00);
      c.selectedBadge = c.editedBadge = rgb(0x000000);
      c.graph = rgb(0x000000);
      c.graphFrame = rgb(0xffffff);
      c.graphGrid = rgb(0x4a4a4a);
      c.graphLabel = c.graphNote = rgb(0xffffff);
      c.graphPresent = rgb(0xa8a8a8);
      t.metrics.rounding = t.metrics.popupRounding = t.metrics.tabRounding = 0;
      t.metrics.scrollbarRounding = 0;
      t.metrics.frameBorder = t.metrics.childBorder = 1;
      t.metrics.tabOverline = 3;
      t.metrics.framePadding = ImVec2(6, 4);
      t.metrics.itemSpacing = ImVec2(8, 4);
      t.metrics.scrollbar = 14;
      t.metrics.disabledAlpha = .6f;
      t.metrics.panelAlpha = t.metrics.preparationAlpha = t.metrics.progressAlpha = 1;
      t.metrics.cornerAlpha = .92f;
      return t;
    }

    // Brown and amber, easy on the eyes at night.
    Theme ember() {
      Theme t{"ember", "Ember", "Warm browns with an amber accent, for the evening.", {}, {}};
      auto &c = t.colors = complete({.text = rgb(0xf3e6d3),
                                     .textDim = rgb(0xb5a18a),
                                     .textSelected = rgb(0xfff6e8),
                                     .region = rgb(0x211a15),
                                     .panel = rgb(0x2e251e),
                                     .subpanel = rgb(0x3b3027),
                                     .tab = rgb(0x2e251e),
                                     .tabHover = rgb(0x4a3b2f),
                                     .accent = rgb(0x99500f),
                                     .accentHover = rgb(0xa35611),
                                     .line = rgb(0xf0a04b),
                                     .field = rgb(0x4d3f33),
                                     .fieldHover = rgb(0x5d4c3e),
                                     .fieldActive = rgb(0x17120e),
                                     .menu = rgb(0x1a1410),
                                     .menuHover = rgb(0x2c231c),
                                     .popup = rgb(0x1a1410),
                                     .input = rgb(0x17120e),
                                     .inputHover = rgb(0x241c16),
                                     .title = rgb(0x17120e),
                                     .outline = rgb(0x5d4c3e),
                                     .scrollActive = rgb(0x8c735e),
                                     .cursor = rgb(0xf0a04b),
                                     .link = rgb(0xf0b06a),
                                     .plotLines = rgb(0xf0a04b),
                                     .tint = rgb(0xfff0dc)});
      c.tabSelected = rgb(0x4d3f33);
      c.sliderEdge = c.line;
      c.checkedBox = c.accent;
      c.error = rgb(0xff937a);
      c.danger = rgb(0xa82828);
      c.dangerHover = rgb(0xc42c2c);
      c.notice = c.status = rgb(0xe0d2bd);
      c.editTarget = c.editing = rgb(0xffc98a);
      c.card = rgb(0x3b3027);
      c.cardBorder = withAlpha(c.line, .85f);
      c.thumb = rgb(0x17120e, .8f);
      c.thumbHover = rgb(0x4a3b2f);
      c.thumbImage = rgb(0x2e251e);
      c.thumbSelected = c.layer = rgb(0x86460d);
      c.thumbSelectedHover = c.layerHover = c.accent;
      c.thumbEdited = rgb(0x4f5a1c);
      c.thumbEditedHover = rgb(0x5a6620);
      c.graph = rgb(0x17120e);
      c.graphFrame = rgb(0x5d4c3e);
      c.graphGrid = rgb(0x3b3027);
      c.graphLabel = rgb(0xb5a18a);
      c.graphNote = rgb(0xe0d2bd);
      c.graphTotal = rgb(0xfff6e8);
      t.metrics.rounding = 5;
      t.metrics.popupRounding = t.metrics.tabRounding = 5;
      t.metrics.framePadding = ImVec2(6, 4);
      t.metrics.itemSpacing = ImVec2(8, 3);
      t.metrics.cornerAlpha = .85f;
      return t;
    }

    // The lowest contrast of the text on the panel's sections.
    float sectionContrast(const Palette &c, ImVec4 text) {
      float lowest = 21;
      for (const auto &under : {c.region, c.panel, c.subpanel, c.tab, c.tabHover})
        lowest = std::min(lowest, contrast(text, under));
      return lowest;
    }
    // `color` moved towards `target` in steps, until text reads on it.
    ImVec4 readableUnder(ImVec4 text, ImVec4 color, ImVec4 target) {
      for (int step = 0; step <= 10; ++step)
        if (const auto tried = mix(color, target, float(step) / 10); contrast(text, tried) >= 4.5f)
          return tried;
      return target;
    }
    ImVec4 betterText(ImVec4 under, ImVec4 preferred) {
      if (contrast(preferred, under) >= 4.5f)
        return preferred;
      const ImVec4 black = rgb(0x101010), white = rgb(0xffffff);
      return contrast(black, under) > contrast(white, under) ? black : white;
    }
    void sections(Palette &c, ImVec4 region) {
      // Panels and tabs a step above and below the background, as Blender's are.
      c.region = c.tabSelected = region;
      c.panel = c.tabHover = c.tableHeader = c.tableBorderLight = shift(region, 13.f / 255);
      c.subpanel = shift(region, 22.f / 255);
      c.tab = shift(region, -13.f / 255);
    }
  } // namespace

  std::span<const Theme> themes() {
    static const Theme list[] = {openRemix(), remixPlus(), graphite(), light(), contrastTheme(), ember()};
    return list;
  }

  const Theme *find(std::string_view id) {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 'a' - 'A') : c; };
    for (const auto &theme : themes())
      if (std::equal(id.begin(), id.end(), theme.id, theme.id + std::strlen(theme.id),
                     [&](char a, char b) { return lower(a) == b; }))
        return &theme;
    return nullptr;
  }

  ImVec4 blend(ImVec4 under, ImVec4 over) { return withAlpha(mix(under, withAlpha(over, under.w), over.w), 1); }

  float contrast(ImVec4 a, ImVec4 b) {
    const auto luminance = [](ImVec4 c) {
      const auto linear = [](float v) { return v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f); };
      return .2126f * linear(c.x) + .7152f * linear(c.y) + .0722f * linear(c.z);
    };
    const float x = luminance(a) + .05f, y = luminance(b) + .05f;
    return std::max(x, y) / std::min(x, y);
  }

  Palette personalize(const Theme &theme, const uint32_t *background, const uint32_t *accent) {
    Palette c = theme.colors;
    if (background) {
      sections(c, rgb(*background));
      if (theme.adapt && sectionContrast(c, c.text) < 4.5f) {
        // A light background on a dark theme, or the reverse: the text, fields and lists come from
        // the theme that suits it, the accent stays this theme's.
        const Palette old = c, &dark = find("graphite")->colors, &pale = find("light")->colors;
        c = sectionContrast(c, dark.text) >= sectionContrast(c, pale.text) ? dark : pale;
        sections(c, old.region);
        applyAccent(c, old.accent, old.accentHover, contrast(old.line, c.panel) >= 3 ? old.line : c.line);
        c.textSelected = betterText(c.accent, old.textSelected);
      }
      if (theme.adapt && sectionContrast(c, c.textDim) < 3)
        c.textDim = mix(c.textDim, c.text, .6f);
    }
    if (accent) {
      const ImVec4 picked = rgb(*accent);
      applyAccent(c, picked, mix(picked, rgb(0xffffff), .12f), picked);
      if (theme.adapt) {
        c.textSelected = betterText(picked, c.textSelected);
        c.sliderEdge = withAlpha(c.text, c.sliderEdge.w);
      }
    }
    if (theme.adapt && (background || accent)) {
      // Pressed buttons and list rows carry the panel's own text.
      c.accentHover = readableUnder(c.textSelected, c.accentHover, c.accent);
      c.buttonActive = readableUnder(c.text, c.buttonActive, c.button);
      for (auto *row : {&c.row, &c.rowHover, &c.rowActive})
        *row = readableUnder(c.text, blend(c.popup, *row), c.popup);
    }
    return c;
  }
} // namespace remix::ui::theme
