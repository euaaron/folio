import QtQuick
import QtQuick.Layouts
import "Format.js" as Format

// What a device in the sidebar is: its name, and each partition's
// whole size and free space. Asked of the device when it opens (a
// phone can take its time answering), so it says it's reading first.
FolioDialog {
    id: dialog

    property var info: null

    title: qsTr("Device Info")
    cardWidth: 480
    visible: false
    onScrimClicked: close()

    function open(row) {
        info = null
        visible = true
        closeButton.forceActiveFocus()
        places.requestDeviceInfo(row)
    }
    function close() { visible = false }

    Keys.onEscapePressed: dialog.close()

    Connections {
        target: places
        function onDeviceInfoReady(answer) { if (dialog.visible) dialog.info = answer }
    }

    FolioText {
        Layout.fillWidth: true
        visible: dialog.info === null
        text: qsTr("Reading…")
        color: theme.foreground
    }
    FolioText {
        Layout.fillWidth: true
        visible: dialog.info !== null
        text: dialog.info ? dialog.info.name : ""
        color: theme.brightForeground
        size: 15
        font.weight: Font.DemiBold
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        visible: dialog.info !== null && (dialog.info.detail.length > 0 || dialog.info.diskSize > 0)
        text: {
            if (!dialog.info)
                return ""
            const parts = []
            if (dialog.info.detail.length > 0)
                parts.push(dialog.info.detail)
            if (dialog.info.diskSize > 0)
                parts.push(Format.size(dialog.info.diskSize))
            return parts.join(" · ")
        }
        color: theme.secondaryForeground
        wrapMode: Text.Wrap
    }
    Repeater {
        model: dialog.info ? dialog.info.partitions : []
        RowLayout {
            Layout.fillWidth: true
            spacing: 14
            // The partition as a donut: used in magenta, free in the
            // accent (free space is the good news, not the alarm); an
            // unmounted partition draws its share of the
            // whole disk instead, and one with neither number draws
            // nothing and lets its note speak.
            Item {
                id: donut
                readonly property real fraction: modelData.usedFraction >= 0
                    ? modelData.usedFraction : modelData.shareFraction
                readonly property bool share: modelData.usedFraction < 0
                Layout.preferredWidth: 72
                Layout.preferredHeight: 72
                Layout.alignment: Qt.AlignVCenter
                visible: fraction >= 0
                Canvas {
                    anchors.fill: parent
                    onPaint: {
                        const ctx = getContext("2d")
                        const centre = width / 2
                        const radius = centre - 7
                        ctx.clearRect(0, 0, width, height)
                        ctx.lineWidth = 11
                        ctx.strokeStyle = theme.accent
                        ctx.beginPath()
                        ctx.arc(centre, centre, radius, 0, Math.PI * 2)
                        ctx.stroke()
                        if (donut.fraction > 0) {
                            ctx.strokeStyle = theme.magenta
                            ctx.beginPath()
                            ctx.arc(centre, centre, radius, -Math.PI / 2,
                                    -Math.PI / 2 + Math.PI * 2 * donut.fraction)
                            ctx.stroke()
                        }
                    }
                    Component.onCompleted: requestPaint()
                }
                FolioText {
                    anchors.centerIn: parent
                    text: qsTr("%1%").arg(Math.round(donut.fraction * 100))
                    color: theme.brightForeground
                    font.weight: Font.DemiBold
                }
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                FolioText {
                    Layout.fillWidth: true
                    text: modelData.name
                    color: theme.foreground
                    font.weight: Font.DemiBold
                    wrapMode: Text.Wrap
                }
                FolioText {
                    Layout.fillWidth: true
                    text: {
                        const parts = []
                        if (modelData.total >= 0)
                            parts.push(qsTr("%1 total").arg(Format.size(modelData.total)))
                        if (modelData.free >= 0)
                            parts.push(Format.free(modelData.free))
                        if (modelData.usedFraction >= 0)
                            parts.push(qsTr("%1% used").arg(Math.round(modelData.usedFraction * 100)))
                        if (modelData.note.length > 0)
                            parts.push(modelData.note)
                        return parts.join(" · ")
                    }
                    color: theme.secondaryForeground
                    wrapMode: Text.Wrap
                }
                RowLayout {
                    visible: donut.visible
                    spacing: 12
                    RowLayout {
                        spacing: 5
                        Rectangle {
                            width: 10; height: 10; radius: 5
                            color: theme.magenta
                            Layout.alignment: Qt.AlignVCenter
                        }
                        FolioText {
                            text: donut.share ? qsTr("This partition") : qsTr("Used")
                            color: theme.secondaryForeground
                        }
                    }
                    RowLayout {
                        spacing: 5
                        Rectangle {
                            width: 10; height: 10; radius: 5
                            color: theme.accent
                            Layout.alignment: Qt.AlignVCenter
                        }
                        FolioText {
                            text: donut.share ? qsTr("Rest of disk") : qsTr("Free")
                            color: theme.secondaryForeground
                        }
                    }
                }
            }
        }
    }
    actions: [
        PlainButton {
            id: closeButton
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Close")
            onClicked: dialog.close()
        }
    ]
}
