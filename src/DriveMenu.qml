import QtQuick

// The menu of a drive in the sidebar: Mount, Eject (or Unmount, as its
// button does), Control Device for an Android phone (scrcpy; opened
// with Ctrl held, the phone's screen goes off while controlled),
// Device Info… (its partitions, their sizes and free space), and
// Format… for a stick, card or other drive plugged in that udisks
// knows, as long as it doesn't hold the system.
FolioMenu {
    id: menu

    // The sidebar's row for the drive: {name, path, release, identity, volume}.
    property var drive: ({})
    // What udisks knows of it (fileOps.driveAt), or empty.
    property var disk: ({})
    // Ctrl was held as the menu opened: controlling the phone then
    // turns its screen off, and the entry says so.
    property bool screenOff: false

    // Mounted already, it's opened; not yet, it's mounted, then opened.
    signal openRequested(var drive)
    signal formatRequested(var disk)
    signal infoRequested(var drive)
    signal pairRequested(var drive)

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside the row.
    function show(row, near, at, controlHeld) {
        drive = row
        screenOff = controlHeld === true
        disk = row.path ? fileOps.driveAt(row.path) : ({})
        openAt(near, at)
        // The first entry is highlighted already, as in the folders' menu.
        currentIndex = 0
    }

    FolioMenuItem {
        text: qsTr("Mount")
        onTriggered: menu.openRequested(menu.drive)
    }
    FolioMenuItem {
        shown: !!menu.drive.release
        text: menu.drive.release === "eject" ? qsTr("Eject") : qsTr("Unmount")
        onTriggered: places.eject(menu.drive.path, menu.drive.identity)
    }
    FolioMenuItem {
        shown: (menu.drive.uri || "").startsWith("mtp://") || !!menu.drive.adbSerial
        text: menu.screenOff ? qsTr("Control Device (screen off)") : qsTr("Control Device")
        tip: qsTr("Hold Ctrl while right-clicking to control with the phone's screen off.")
        onTriggered: places.controlDevice(menu.drive, menu.screenOff)
    }
    FolioMenuItem {
        shown: !!menu.drive.pairEndpoint
        text: qsTr("Pair for WiFi…")
        tip: qsTr("Pair wireless debugging once, so this phone mounts and controls over WiFi.")
        onTriggered: menu.pairRequested(menu.drive)
    }
    FolioMenuItem {
        text: qsTr("Device Info…")
        onTriggered: menu.infoRequested(menu.drive)
    }
    MenuLine { shown: menu.disk.id !== undefined }
    FolioMenuItem {
        shown: menu.disk.id !== undefined
        text: qsTr("Format…")
        onTriggered: menu.formatRequested(menu.disk)
    }
}
