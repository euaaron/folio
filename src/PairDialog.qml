import QtQuick
import QtQuick.Layouts

// Pairing wireless debugging once, from Devices instead of a
// terminal: on the phone, Depuração por Wi-Fi > Parear dispositivo
// com código de pareamento shows a 6-digit code; typing it here
// runs `adb pair`, after which the phone connects, mounts and
// controls over WiFi on its own. The code goes to adb over stdin,
// never a log.
FolioDialog {
    id: dialog

    property string endpoint: ""
    property string problem: ""
    property bool pairing: false

    title: qsTr("Pair for WiFi")
    visible: endpoint.length > 0
    onScrimClicked: close()

    function open(pairEndpoint) {
        problem = ""
        pairing = false
        endpoint = pairEndpoint
        field.text = ""
        field.forceActiveFocus()
    }
    function close() {
        endpoint = ""
        problem = ""
        pairing = false
    }
    function submit() {
        if (pairing)
            return
        pairing = true
        problem = ""
        places.pairAdb(endpoint, field.text)
    }

    Connections {
        target: places
        function onPairingFinished(ok, message) {
            if (dialog.endpoint.length === 0)
                return
            dialog.pairing = false
            if (ok)
                dialog.close()
            else
                dialog.problem = message
        }
    }

    Keys.onEscapePressed: dialog.close()

    FolioText {
        Layout.fillWidth: true
        horizontalAlignment: Text.AlignLeft
        text: qsTr("On the phone, open Wireless debugging and tap “Pair device with pairing code”. Type the 6-digit code it shows:")
        wrapMode: Text.Wrap
    }
    PlainField {
        id: field
        Layout.fillWidth: true
        enabled: !dialog.pairing
        inputMethodHints: Qt.ImhDigitsOnly
        maximumLength: 6
        onAccepted: dialog.submit()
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
            onClicked: dialog.close()
        },
        PlainButton {
            width: Math.min(implicitWidth, dialog.actionsWidth)
            text: dialog.pairing ? qsTr("Pairing…") : qsTr("Pair")
            primary: true
            onClicked: dialog.submit()
        }
    ]
}
