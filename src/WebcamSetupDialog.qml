import QtQuick
import QtQuick.Layouts

// The first time a phone is used as a webcam — or a different
// phone, with different cameras — its cameras need virtual webcam
// devices named for it. That's one admin step: this dialog explains
// it, and confirming runs it through a pkexec prompt, after which
// the service turns on by itself.
FolioDialog {
    id: dialog

    property string phoneName: ""
    property var labels: []
    property string problem: ""
    property bool settingUp: false

    title: qsTr("Set up phone webcam")
    visible: phoneName.length > 0
    onScrimClicked: close()

    function open(name, cameraLabels) {
        problem = ""
        settingUp = false
        phoneName = name
        labels = cameraLabels
    }
    function close() {
        if (settingUp)
            return
        places.cancelWebcamSetup()
        phoneName = ""
        labels = []
        problem = ""
    }
    function submit() {
        if (settingUp)
            return
        settingUp = true
        problem = ""
        places.confirmWebcamSetup()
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
            } else {
                dialog.problem = message
            }
        }
    }

    Keys.onEscapePressed: dialog.close()

    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: qsTr("%1's cameras will appear in other apps as:").arg(dialog.phoneName)
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: dialog.labels.join("\n")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: qsTr("Creating those virtual webcam devices is a one-time step that needs administrator permission. Folio asks once, then turns the webcam service on.")
        wrapMode: Text.Wrap
    }
    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        visible: dialog.problem.length > 0
        text: dialog.problem
        color: theme.red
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
            text: dialog.settingUp ? qsTr("Setting up…") : qsTr("Set up")
            primary: true
            enabled: !dialog.settingUp
            onClicked: dialog.submit()
        }
    ]
}
