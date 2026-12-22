import QtQuick

// The menu of a drive in the sidebar: Mount, Eject (or Unmount, as its
// button does), Device Info… (its partitions, their sizes and free
// space), and Format… for a stick, card or other drive plugged in
// that udisks knows, as long as it doesn't hold the system.
FolioMenu {
    id: menu

    // The sidebar's row for the drive: {name, path, release, identity, volume}.
    property var drive: ({})
    // What udisks knows of it (fileOps.driveAt), or empty.
    property var disk: ({})

    // Mounted already, it's opened; not yet, it's mounted, then opened.
    signal openRequested(var drive)
    signal formatRequested(var disk)
    signal infoRequested(var drive)

    // Opens at the pointer (`at`, in the window), or (from the keyboard)
    // beside the row.
    function show(row, near, at) {
        drive = row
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
