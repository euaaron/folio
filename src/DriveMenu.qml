import QtQuick

// The menu of a drive in the sidebar: Mount, Eject (or Unmount, as its
// button does), for an Android phone Control Device (scrcpy, with the
// phone's screen on or off) and Use as Webcam (its cameras become
// webcams other apps list and pick from), Device Info… (its partitions, their
// sizes and free space), and Format… for a stick, card or other drive
// plugged in that udisks knows, as long as it doesn't hold the system.
FolioMenu {
    // Not `menu`: FolioMenu's own root id is `menu`, and an inner
    // delegate resolving `menu` to that leaves `menu.drive`
    // undefined and the entry never fires.
    id: driveMenu

    // The sidebar's row for the drive: {name, path, release, identity, volume}.
    property var drive: ({})
    // What udisks knows of it (fileOps.driveAt), or empty.
    property var disk: ({})
    // The phone-webcam service is running: the entry stops it
    // instead of starting it.
    property bool webcamOn: false

    readonly property bool android: (drive.uri || "").startsWith("mtp://") || !!drive.adbSerial

    // Mounted already, it's opened; not yet, it's mounted, then opened.
    signal openRequested(var drive)
    signal formatRequested(var disk)
    signal infoRequested(var drive)
    signal pairRequested(var drive)

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside the row.
    function show(row, near, at) {
        drive = row
        disk = row.path ? fileOps.driveAt(row.path) : ({})
        webcamOn = android && typeof places.webcamRunning === "function"
                   && places.webcamRunning(row)
        // The Control Device submenu shows only for an Android
        // phone. Menu makes its entry itself, so it's set here
        // rather than bound where it's declared.
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (entry && entry.subMenu)
                entry.shown = entry.subMenu === controlMenu ? android : true
        }
        openAt(near, at)
        // The first entry is highlighted already, as in the folders' menu.
        currentIndex = 0
    }

    Connections {
        target: places
        function onWebcamChanged() {
            if (driveMenu.android && typeof places.webcamRunning === "function")
                driveMenu.webcamOn = places.webcamRunning(driveMenu.drive)
        }
    }

    FolioMenuItem {
        text: qsTr("Mount")
        onTriggered: driveMenu.openRequested(driveMenu.drive)
    }
    FolioMenuItem {
        shown: !!driveMenu.drive.release
        text: driveMenu.drive.release === "eject" ? qsTr("Eject") : qsTr("Unmount")
        onTriggered: places.eject(driveMenu.drive.path, driveMenu.drive.identity)
    }
    FolioMenu {
        id: controlMenu
        title: qsTr("Control Device")
        FolioMenuItem {
            text: qsTr("Screen on")
            onTriggered: places.controlDevice(driveMenu.drive, false)
        }
        FolioMenuItem {
            text: qsTr("Screen off")
            tip: qsTr("The phone's screen goes dark while it's controlled.")
            onTriggered: places.controlDevice(driveMenu.drive, true)
        }
    }
    FolioMenuItem {
        shown: driveMenu.android
        text: driveMenu.webcamOn ? qsTr("Stop Webcam") : qsTr("Use as Webcam")
        tip: qsTr("Pick which of the phone's cameras become webcams other apps list. One stays on until Stop Webcam, with no window, even with Folio closed.")
        onTriggered: places.toggleWebcam(driveMenu.drive)
    }
    FolioMenuItem {
        shown: !!driveMenu.drive.pairEndpoint
        text: qsTr("Pair for WiFi…")
        tip: qsTr("Pair wireless debugging once, so this phone mounts and controls over WiFi.")
        onTriggered: driveMenu.pairRequested(driveMenu.drive)
    }
    FolioMenuItem {
        text: qsTr("Device Info…")
        onTriggered: driveMenu.infoRequested(driveMenu.drive)
    }
    MenuLine { shown: driveMenu.disk.id !== undefined }
    FolioMenuItem {
        shown: driveMenu.disk.id !== undefined
        text: qsTr("Format…")
        onTriggered: driveMenu.formatRequested(driveMenu.disk)
    }

}
