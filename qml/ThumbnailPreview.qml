pragma ComponentBehavior: Bound

import QtQuick

Rectangle {
    id: preview

    required property string thumbnailId
    required property var thumbnailVersion
    required property var thumbnailGeneration
    property int targetWidth: 184
    property int targetHeight: 184
    property string accessibleName: qsTr("Media preview")
    property string mediaLabel: qsTr("Media")
    property bool compact: false
    property int fillMode: Image.PreserveAspectCrop

    readonly property url source: previewImage.source
    readonly property int status: previewImage.status
    readonly property string requestIdentity: thumbnailId + "|"
                                              + thumbnailVersion + "|"
                                              + thumbnailGeneration
    property int retryAttempt: 0
    property bool automaticRetryUsed: false

    function retryNow() {
        automaticRetry.stop()
        automaticRetryUsed = true
        retryAttempt += 1
    }

    color: FluentTheme.surfaceSecondary
    clip: true
    Accessible.name: accessibleName
    Accessible.description: previewImage.status === Image.Error
                            ? (preview.compact ? qsTr("Preview unavailable")
                                               : qsTr("Preview unavailable. Select Retry preview to try again."))
                            : previewImage.status === Image.Loading
                              ? qsTr("Preview is loading")
                              : qsTr("Media preview")

    onRequestIdentityChanged: {
        automaticRetry.stop()
        automaticRetryUsed = false
        retryAttempt = 0
    }

    Image {
        id: previewImage

        anchors.fill: parent
        source: preview.thumbnailId
                ? "image://thumbs/"
                  + preview.thumbnailId
                  + "?w=" + preview.targetWidth
                  + "&h=" + preview.targetHeight
                  + "&rev=" + preview.thumbnailVersion
                  + "&gen=" + preview.thumbnailGeneration
                  + "&attempt=" + preview.retryAttempt
                : ""
        fillMode: preview.fillMode
        asynchronous: true
        cache: false
        Accessible.name: preview.accessibleName

        onStatusChanged: {
            if (status === Image.Error
                    && preview.thumbnailId
                    && !preview.automaticRetryUsed) {
                automaticRetry.restart()
            } else if (status !== Image.Error) {
                automaticRetry.stop()
            }
        }
    }

    // Small tiles show the media type (or a warning) instead of text that
    // would be too small to read; activating a failed tile retries it.
    FluentIcon {
        anchors.centerIn: parent
        visible: preview.compact && previewImage.status !== Image.Ready
        glyph: previewImage.status === Image.Error
               ? FluentTheme.glyphWarning
               : preview.mediaLabel === "Video" ? FluentTheme.glyphVideo : FluentTheme.glyphPhoto
        color: FluentTheme.textTertiary
    }

    TapHandler {
        enabled: preview.compact && previewImage.status === Image.Error && preview.thumbnailId
        onTapped: preview.retryNow()
    }

    Column {
        anchors.centerIn: parent
        width: Math.max(48, parent.width - 8)
        spacing: FluentTheme.space8
        visible: !preview.compact && previewImage.status !== Image.Ready

        FluentIcon {
            anchors.horizontalCenter: parent.horizontalCenter
            glyph: previewImage.status === Image.Error
                   ? FluentTheme.glyphWarning
                   : preview.mediaLabel === "Video" ? FluentTheme.glyphVideo : FluentTheme.glyphPhoto
            size: 24
            color: FluentTheme.textTertiary
        }

        Text {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            text: previewImage.status === Image.Loading
                  ? qsTr("Loading preview…")
                  : preview.thumbnailId ? qsTr("Preview unavailable") : qsTr("Preview not available")
            color: FluentTheme.textSecondary
            font.family: FluentTheme.fontFamily
            font.pixelSize: FluentTheme.fontCaption
            wrapMode: Text.Wrap
        }

        FluentButton {
            id: retryButton

            anchors.horizontalCenter: parent.horizontalCenter
            visible: previewImage.status === Image.Error && preview.thumbnailId
            kind: "subtle"
            iconGlyph: FluentTheme.glyphRefresh
            text: qsTr("Retry preview")
            focusPolicy: Qt.StrongFocus
            accessibleDescription: qsTr("Try loading the preview again")
            onClicked: preview.retryNow()
        }
    }

    Timer {
        id: automaticRetry
        interval: 2000
        repeat: false
        onTriggered: {
            if (previewImage.status === Image.Error
                    && preview.thumbnailId
                    && !preview.automaticRetryUsed) {
                preview.automaticRetryUsed = true
                preview.retryAttempt += 1
            }
        }
    }
}
