pragma Singleton

import QtQuick

// Design tokens aligned with the WinUI 3 (Windows 11) theme resources.  The
// FluentWinUI3 Quick Controls style draws the stock controls; these tokens keep
// the app's own items (rows, panes, strips) consistent with it.
QtObject {
    readonly property SystemPalette systemPalette: SystemPalette {
        colorGroup: SystemPalette.Active
    }
    readonly property real systemWindowLuminance: 0.2126 * systemPalette.window.r
                                                   + 0.7152 * systemPalette.window.g
                                                   + 0.0722 * systemPalette.window.b
    readonly property int systemColorScheme: Application.styleHints.colorScheme
    readonly property bool darkMode: systemColorScheme === Qt.ColorScheme.Dark
                                     ? true
                                     : systemColorScheme === Qt.ColorScheme.Light
                                       ? false
                                       : !systemPalette.window.valid
                                         || systemWindowLuminance < 0.5

    // Typography.  Resolve Segoe UI Variable on Windows 11 with Segoe UI fallback.
    // strongFontFamily is kept for dialogs that still select the semibold face by family name.
    readonly property string fontFamily: {
        const families = Qt.fontFamilies()
        if (families.indexOf("Segoe UI Variable Text") >= 0)
            return "Segoe UI Variable Text"
        if (families.indexOf("Segoe UI Variable") >= 0)
            return "Segoe UI Variable"
        return "Segoe UI"
    }
    readonly property string strongFontFamily: "Segoe UI Semibold"
    readonly property string monoFontFamily: "Consolas"
    readonly property var fontFeaturesTabular: ({ "tnum": 1 })
    // Ships with Windows 11, the supported platform.
    readonly property string iconFont: "Segoe Fluent Icons"
    readonly property int fontCaption: 12
    readonly property int fontBody: 14
    readonly property int fontSubtitle: 20
    readonly property int iconSize: 16

    readonly property int controlRadius: 4
    readonly property int surfaceRadius: 8
    readonly property int space4: 4
    readonly property int space8: 8
    readonly property int space12: 12
    readonly property int space16: 16
    readonly property int space24: 24

    // Row, shell, and control metrics shared across the main window.
    readonly property int controlHeight: 32
    readonly property int titleBarHeight: 44
    readonly property int navRailWidth: 64
    readonly property int commandBarHeight: 48
    readonly property int statusBarHeight: 28

    // Neutral layers: the window base (command bar, sidebar, status bar) and the
    // raised content layer that holds the results.
    readonly property color canvas: darkMode ? "#202020" : "#E4E7EC"
    readonly property color layer: darkMode ? "#282828" : "#ECEFF4"
    readonly property color surface: darkMode ? "#2B2B2B" : "#F7F8FA"
    readonly property color surfaceSecondary: darkMode ? "#262626" : "#E6E9EF"
    readonly property color surfaceHover: darkMode ? Qt.rgba(1, 1, 1, 0.0605)
                                                   : Qt.rgba(0, 0, 0, 0.075)
    readonly property color surfacePressed: darkMode ? Qt.rgba(1, 1, 1, 0.0419)
                                                     : Qt.rgba(0, 0, 0, 0.12)
    readonly property color stroke: darkMode ? Qt.rgba(1, 1, 1, 0.0837)
                                             : Qt.rgba(0, 0, 0, 0.15)
    readonly property color strokeStrong: darkMode ? Qt.rgba(1, 1, 1, 0.16)
                                                   : Qt.rgba(0, 0, 0, 0.26)

    readonly property color textPrimary: darkMode ? "#FFFFFF" : "#111318"
    readonly property color textSecondary: darkMode ? "#C5C5C5" : "#3C424D"
    readonly property color textTertiary: darkMode ? "#8B8B8B" : "#555D6B"
    readonly property color textDisabled: darkMode ? "#5D5D5D" : "#7A8290"

    readonly property color scrollbarTrack: darkMode ? "#383838" : "#D8DCE3"
    readonly property color scrollbarThumb: darkMode ? "#A0A0A0" : "#7D8594"
    readonly property color scrollbarThumbHover: darkMode ? "#C5C5C5" : "#5D6575"
    readonly property color scrollbarThumbPressed: darkMode ? "#FFFFFF" : "#3E4554"

    // The accent follows the Windows accent colour, adjusted the same way WinUI
    // derives AccentFillColorDefault for each theme.
    readonly property color systemAccent: systemPalette.accent.valid
                                          ? systemPalette.accent : "#0078D4"
    readonly property color accentFill: darkMode ? Qt.tint(systemAccent, Qt.rgba(1, 1, 1, 0.42))
                                                 : Qt.tint(systemAccent, Qt.rgba(0, 0, 0, 0.20))
    readonly property color accentHover: darkMode ? Qt.tint(accentFill, Qt.rgba(0, 0, 0, 0.10))
                                                  : Qt.tint(accentFill, Qt.rgba(1, 1, 1, 0.10))
    readonly property color accentPressed: darkMode ? Qt.tint(accentFill, Qt.rgba(0, 0, 0, 0.20))
                                                    : Qt.tint(accentFill, Qt.rgba(1, 1, 1, 0.20))
    readonly property color accent: accentFill
    readonly property color accentText: darkMode ? "#000000" : "#FFFFFF"
    readonly property color accentTextDisabled: darkMode ? "#8E8E8E" : "#5F6672"
    readonly property color selectionFill: withAlpha(accentFill, darkMode ? 0.16 : 0.17)

    readonly property color danger: darkMode ? "#FF99A4" : "#B42318"
    readonly property color dangerFill: "#C42B1C"
    readonly property color dangerHover: "#B12618"
    readonly property color dangerPressed: "#9F2116"
    readonly property color dangerText: "#FFFFFF"
    readonly property color warning: darkMode ? "#FCE100" : "#7A4600"
    readonly property color success: darkMode ? "#6CCB5F" : "#0B5E0B"
    readonly property color info: darkMode ? "#99EBFF" : "#004B91"

    // InfoBar backgrounds (SystemFillColor*Background).
    readonly property color dangerBackground: darkMode ? "#442726" : "#F7D4D8"
    readonly property color warningBackground: darkMode ? "#433519" : "#F8E5B5"
    readonly property color successBackground: darkMode ? "#393D1B" : "#CFEBD0"

    // Semantic triage, media badge, and Mica surface tokens.
    readonly property color keepPillBg: darkMode ? "#1E3A24" : "#CFEBD0"
    readonly property color keepPillText: darkMode ? "#6CCB5F" : "#0B5E0B"
    readonly property color removePillBg: darkMode ? "#442726" : "#F7D4D8"
    readonly property color removePillText: darkMode ? "#FF99A4" : "#A61C12"
    readonly property color mediaBadgeBg: darkMode ? Qt.rgba(0, 0, 0, 0.72)
                                                   : Qt.rgba(0.11, 0.11, 0.11, 0.78)
    readonly property color mediaBadgeText: "#FFFFFF"
    readonly property color micaCardSurface: darkMode ? Qt.rgba(1, 1, 1, 0.0512)
                                                      : Qt.rgba(0.95, 0.96, 0.98, 0.84)
    readonly property color floatingDockBg: darkMode ? Qt.rgba(0.17, 0.17, 0.17, 0.92)
                                                     : Qt.rgba(0.91, 0.93, 0.96, 0.96)
    readonly property color micaChromeTint: darkMode ? "transparent"
                                                     : Qt.rgba(0.84, 0.87, 0.91, 0.55)

    // Overview media donut and quick-start card accent tokens (Light/Dark WCAG contrast).
    readonly property color chartVideos: darkMode ? "#4CC2FF" : "#0067C0"
    readonly property color chartPhotos: darkMode ? "#4DD0C5" : "#007A6E"
    readonly property color chartTrack: darkMode ? Qt.rgba(1, 1, 1, 0.12)
                                                 : Qt.rgba(0, 0, 0, 0.10)
    readonly property color quickStartHighCopies: darkMode ? "#6BD9CE" : "#007A6E"
    readonly property color quickStartPhotos: darkMode ? "#F5B861" : "#9A5B00"

    // Segoe Fluent Icons / Segoe MDL2 Assets code points.
    readonly property string glyphBrightness: "\uE706"
    readonly property string glyphQuietHours: "\uE708"
    readonly property string glyphAdd: "\uE710"
    readonly property string glyphCancel: "\uE711"
    readonly property string glyphSettings: "\uE713"
    readonly property string glyphVideo: "\uE714"
    readonly property string glyphSearch: "\uE721"
    readonly property string glyphRefresh: "\uE72C"
    readonly property string glyphLock: "\uE72E"
    readonly property string glyphBlocked: "\uE733"
    readonly property string glyphCheckMark: "\uE73E"
    readonly property string glyphDeleteItem: "\uE74D"
    readonly property string glyphPlay: "\uE768"
    readonly property string glyphPause: "\uE769"
    readonly property string glyphSystem: "\uE770"
    readonly property string glyphTheme: "\uE790"
    readonly property string glyphWarning: "\uE7BA"
    readonly property string glyphError: "\uE783"
    readonly property string glyphOpenFile: "\uE8A7"
    readonly property string glyphFolder: "\uE8B7"
    readonly property string glyphChromeClose: "\uE8BB"
    readonly property string glyphClearSelection: "\uE8E6"
    readonly property string glyphViewAll: "\uE8A9"
    readonly property string glyphHome: "\uE80F"
    readonly property string glyphHistory: "\uE81C"
    readonly property string glyphFolderOpen: "\uE838"
    readonly property string glyphChromeMinimize: "\uE921"
    readonly property string glyphChromeMaximize: "\uE922"
    readonly property string glyphChromeRestore: "\uE923"
    readonly property string glyphCompleted: "\uE930"
    readonly property string glyphInfo: "\uE946"
    readonly property string glyphHealth: "\uE95E"
    readonly property string glyphDiagnostic: "\uE9D9"
    readonly property string glyphChevronUpSmall: "\uE96D"
    readonly property string glyphChevronDownSmall: "\uE96E"
    readonly property string glyphChevronRightSmall: "\uE970"
    readonly property string glyphPhoto: "\uEB9F"
    readonly property string glyphHardDrive: "\uEDA2"

    function withAlpha(value, opacity) {
        return Qt.rgba(value.r, value.g, value.b, opacity)
    }

    function toneColor(tone) {
        switch (tone) {
        case "danger":
        case "error":
            return danger
        case "warning":
            return warning
        case "success":
            return success
        case "info":
            return info
        default:
            return accent
        }
    }

    function toneBackground(tone) {
        switch (tone) {
        case "danger":
        case "error":
            return dangerBackground
        case "warning":
            return warningBackground
        case "success":
            return successBackground
        default:
            return "transparent"
        }
    }

    function toneGlyph(tone) {
        switch (tone) {
        case "danger":
        case "error":
            return glyphError
        case "warning":
            return glyphWarning
        default:
            return glyphInfo
        }
    }

    function normalizedRootKey(locator) {
        const normalized = String(locator || "").trim().replace(/\\/g, "/")
        if (normalized.length >= 2 && normalized.charAt(1) === ":")
            return normalized.charAt(0).toUpperCase() + ":/"
        if (normalized.indexOf("//") === 0) {
            let parts = normalized.slice(2).split("/").filter(function(segment) {
                return segment.length > 0
            })
            if (parts.length >= 2 && parts[0] === "?"
                    && parts[1].toLowerCase() === "unc") {
                parts = parts.slice(2)
            }
            if (parts.length >= 2)
                return ("//" + parts[0] + "/" + parts[1] + "/").toLowerCase()
        }
        return normalized.toLowerCase()
    }
}
