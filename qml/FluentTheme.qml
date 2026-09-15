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

    // Typography.  Weight is expressed with font.weight; strongFontFamily is
    // kept for dialogs that still select the semibold face by family name.
    readonly property string fontFamily: "Segoe UI"
    readonly property string strongFontFamily: "Segoe UI Semibold"
    readonly property string monoFontFamily: "Consolas"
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

    // Row and control metrics shared by the main-window lists.
    readonly property int controlHeight: 32
    readonly property int commandBarHeight: 48
    readonly property int statusBarHeight: 28

    // Neutral layers: the window base (command bar, sidebar, status bar) and the
    // raised content layer that holds the results.
    readonly property color canvas: darkMode ? "#202020" : "#F3F3F3"
    readonly property color layer: darkMode ? "#282828" : "#FBFBFB"
    readonly property color surface: darkMode ? "#2B2B2B" : "#FFFFFF"
    readonly property color surfaceSecondary: darkMode ? "#262626" : "#F9F9F9"
    readonly property color surfaceHover: darkMode ? Qt.rgba(1, 1, 1, 0.0605)
                                                   : Qt.rgba(0, 0, 0, 0.0373)
    readonly property color surfacePressed: darkMode ? Qt.rgba(1, 1, 1, 0.0419)
                                                     : Qt.rgba(0, 0, 0, 0.0241)
    readonly property color stroke: darkMode ? Qt.rgba(1, 1, 1, 0.0837)
                                             : Qt.rgba(0, 0, 0, 0.0803)
    readonly property color strokeStrong: darkMode ? Qt.rgba(1, 1, 1, 0.16)
                                                   : Qt.rgba(0, 0, 0, 0.16)

    readonly property color textPrimary: darkMode ? "#FFFFFF" : "#1B1B1B"
    readonly property color textSecondary: darkMode ? "#C5C5C5" : "#5F5F5F"
    readonly property color textTertiary: darkMode ? "#8B8B8B" : "#8A8A8A"
    readonly property color textDisabled: darkMode ? "#5D5D5D" : "#A3A3A3"

    readonly property color scrollbarTrack: darkMode ? "#383838" : "#E4E4E4"
    readonly property color scrollbarThumb: darkMode ? "#A0A0A0" : "#6B6B6B"
    readonly property color scrollbarThumbHover: darkMode ? "#C5C5C5" : "#505050"
    readonly property color scrollbarThumbPressed: darkMode ? "#FFFFFF" : "#303030"

    // The accent follows the Windows accent colour, adjusted the same way WinUI
    // derives AccentFillColorDefault for each theme.
    readonly property color systemAccent: systemPalette.accent.valid
                                          ? systemPalette.accent : "#0078D4"
    readonly property color accentFill: darkMode ? Qt.tint(systemAccent, Qt.rgba(1, 1, 1, 0.42))
                                                 : Qt.tint(systemAccent, Qt.rgba(0, 0, 0, 0.14))
    readonly property color accentHover: darkMode ? Qt.tint(accentFill, Qt.rgba(0, 0, 0, 0.10))
                                                  : Qt.tint(accentFill, Qt.rgba(1, 1, 1, 0.10))
    readonly property color accentPressed: darkMode ? Qt.tint(accentFill, Qt.rgba(0, 0, 0, 0.20))
                                                    : Qt.tint(accentFill, Qt.rgba(1, 1, 1, 0.20))
    readonly property color accent: accentFill
    readonly property color accentText: darkMode ? "#000000" : "#FFFFFF"
    readonly property color selectionFill: withAlpha(accentFill, darkMode ? 0.16 : 0.12)

    readonly property color danger: darkMode ? "#FF99A4" : "#C42B1C"
    readonly property color dangerFill: "#C42B1C"
    readonly property color dangerHover: "#B12618"
    readonly property color dangerPressed: "#9F2116"
    readonly property color dangerText: "#FFFFFF"
    readonly property color warning: darkMode ? "#FCE100" : "#9D5D00"
    readonly property color success: darkMode ? "#6CCB5F" : "#0F7B0F"
    readonly property color info: darkMode ? "#99EBFF" : "#005FB7"

    // InfoBar backgrounds (SystemFillColor*Background).
    readonly property color dangerBackground: darkMode ? "#442726" : "#FDE7E9"
    readonly property color warningBackground: darkMode ? "#433519" : "#FFF4CE"
    readonly property color successBackground: darkMode ? "#393D1B" : "#DFF6DD"

    // Segoe Fluent Icons / Segoe MDL2 Assets code points.
    readonly property string glyphAdd: "\uE710"
    readonly property string glyphCancel: "\uE711"
    readonly property string glyphSettings: "\uE713"
    readonly property string glyphVideo: "\uE714"
    readonly property string glyphRefresh: "\uE72C"
    readonly property string glyphLock: "\uE72E"
    readonly property string glyphBlocked: "\uE733"
    readonly property string glyphDeleteItem: "\uE74D"
    readonly property string glyphPlay: "\uE768"
    readonly property string glyphPause: "\uE769"
    readonly property string glyphWarning: "\uE7BA"
    readonly property string glyphError: "\uE783"
    readonly property string glyphOpenFile: "\uE8A7"
    readonly property string glyphFolder: "\uE8B7"
    readonly property string glyphFolderOpen: "\uE838"
    readonly property string glyphInfo: "\uE946"
    readonly property string glyphHealth: "\uE95E"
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
}
