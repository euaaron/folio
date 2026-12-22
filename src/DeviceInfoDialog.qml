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
    cardWidth: 440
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
                    if (modelData.total > 0 && modelData.free >= 0)
                        parts.push(qsTr("%1% used").arg(Math.round(100 * (modelData.total - modelData.free) / modelData.total)))
                    if (modelData.note.length > 0)
                        parts.push(modelData.note)
                    return parts.join(" · ")
                }
                color: theme.secondaryForeground
                wrapMode: Text.Wrap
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
