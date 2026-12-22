import QtQuick
import QtQuick.Layouts

// Turning the phone webcam on: pick which cameras to enable. One
// enabled camera (the default, a front one) streams until Stop
// Webcam, so apps always open a device that already has a format.
// Several rotate on demand — only one can run at a time — which
// can leave an app staring at a black or white picture, so the
// dialog warns. Every camera gets a virtual device once, through
// one pkexec prompt on first use (or a different phone); after
// that the selection is config only and confirming never asks
// again. A camera left off still appears in app lists — its
// device exists — it just never streams.
FolioDialog {
    id: dialog

    property string phoneName: ""
    property var labels: []
    property var selected: []
    property var present: []
    property string problem: ""
    property bool settingUp: false

    readonly property int enabledCount: selected.filter(on => on).length
    // Every camera's virtual device already exists: no
    // administrator step this time, whatever the selection.
    readonly property bool devicesMatch: labels.every(
        label => present.includes(label))

    title: qsTr("Use as Webcam")
    visible: phoneName.length > 0
    onScrimClicked: close()

    function open(name, cameraLabels, checked, presentLabels) {
        problem = ""
        settingUp = false
        phoneName = name
        labels = cameraLabels
        present = presentLabels
        selected = cameraLabels.map((label, index) => checked.includes(index))
    }
    function close() {
        if (settingUp)
            return
        places.cancelWebcamSetup()
        phoneName = ""
        labels = []
        selected = []
        present = []
        problem = ""
    }
    function submit() {
        if (settingUp || enabledCount === 0)
            return
        settingUp = true
        problem = ""
        const indices = []
        selected.forEach((on, index) => { if (on) indices.push(index) })
        places.confirmWebcamSetup(indices)
    }

    Connections {
        target: places
        function onWebcamSetupFinished(ok, message) {
            if (dialog.phoneName.length === 0)
                return
            dialog.settingUp = false
            if (ok) {
                dialog.phoneName = ""
                dialog.labels = []
                dialog.selected = []
                dialog.present = []
            } else {
                dialog.problem = message
            }
        }
    }

    Keys.onEscapePressed: dialog.close()

    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        color: theme.foreground
        lineHeight: 1.3
        text: qsTr("Which of %1's cameras should Folio feed?").arg(dialog.phoneName)
        wrapMode: Text.Wrap
    }
    Rectangle {
        Layout.fillWidth: true
        implicitHeight: cameraList.implicitHeight + 20
        radius: 8
        color: theme.lighterBackground
        ColumnLayout {
            id: cameraList
            anchors.fill: parent
            anchors.margins: 10
            spacing: 6
            Repeater {
                model: dialog.labels
                FolioCheckBox {
                    required property string modelData
                    required property int index
                    Layout.fillWidth: true
                    text: modelData
                    checked: dialog.selected[index] === true
                    enabled: !dialog.settingUp
                    onToggled: {
                        const next = dialog.selected.slice()
                        next[index] = checked
                        dialog.selected = next
                    }
                }
            }
        }
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.enabledCount === 1
        color: theme.foreground
        lineHeight: 1.3
        text: qsTr("One camera stays on until you choose Stop Webcam, so apps always find it ready.")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.enabledCount > 1
        color: theme.yellow
        lineHeight: 1.3
        text: qsTr("With several cameras enabled, only one runs at a time and Folio switches to whichever an app picks. That can leave an app with a black or white picture; one camera is more reliable.")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.enabledCount < dialog.labels.length
        color: theme.foreground
        lineHeight: 1.3
        text: qsTr("Cameras left off still appear in app lists, but Folio never feeds them.")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: !dialog.devicesMatch
        color: theme.foreground
        lineHeight: 1.3
        text: qsTr("Creating the virtual webcam devices needs administrator permission. Folio asks once, then turns the webcam service on.")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.problem.length > 0
        text: dialog.problem
        color: theme.red
        lineHeight: 1.3
        wrapMode: Text.Wrap
    }
    actions: [
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: qsTr("Cancel")
            enabled: !dialog.settingUp
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.settingUp ? qsTr("Setting up…") : qsTr("Turn on")
            primary: true
            enabled: !dialog.settingUp && dialog.enabledCount > 0
            onClicked: dialog.submit()
        }
    ]
}
