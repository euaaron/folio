import QtQuick

// The menu of a drive in the sidebar: Mount, Eject (or Unmount, as its
// button does), for an Android phone Control Device (scrcpy, with the
// phone's screen on or off) and Use as Webcam (its cameras, streamed
// to a virtual webcam device), Device Info… (its partitions, their
// sizes and free space), and Format… for a stick, card or other drive
// plugged in that udisks knows, as long as it doesn't hold the system.
FolioMenu {
    id: menu

    // The sidebar's row for the drive: {name, path, release, identity, volume}.
    property var drive: ({})
    // What udisks knows of it (fileOps.driveAt), or empty.
    property var disk: ({})
    // The phone's cameras ({id, label}), as scrcpy lists them; empty
    // while they're being asked for.
    property var cameras: []
    property bool camerasLoading: false
    // The phone is already streaming as a webcam: Stop replaces the
    // camera submenu.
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
        cameras = []
        camerasLoading = false
        webcamOn = android && typeof places.webcamRunning === "function"
                   && places.webcamRunning(row)
        // Submenus (Control Device, Use as Webcam) show only for an
        // Android phone, and the webcam one not while it's already
        // streaming. Menu makes their entries itself, so they're set
        // here rather than bound where they're declared.
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (entry && entry.subMenu)
                entry.shown = entry.subMenu === controlMenu ? android
                            : entry.subMenu === webcamMenu ? android && !webcamOn : true
        }
        openAt(near, at)
        // The first entry is highlighted already, as in the folders' menu.
        currentIndex = 0
    }

    Connections {
        target: places
        function onCamerasReady(serial, list) {
            // The answer is for the phone this menu is about, or for
            // one it was about before: only the current row counts.
            if (!menu.android)
                return
            menu.cameras = list
            menu.camerasLoading = false
        }
        function onWebcamChanged() {
            if (menu.android && typeof places.webcamRunning === "function")
                menu.webcamOn = places.webcamRunning(menu.drive)
        }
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
    FolioMenu {
        id: controlMenu
        title: qsTr("Control Device")
        FolioMenuItem {
            text: qsTr("Screen on")
            onTriggered: places.controlDevice(menu.drive, false)
        }
        FolioMenuItem {
            text: qsTr("Screen off")
            tip: qsTr("The phone's screen goes dark while it's controlled.")
            onTriggered: places.controlDevice(menu.drive, true)
        }
    }
    FolioMenu {
        id: webcamMenu
        title: qsTr("Use as Webcam")
        // Asking the phone its cameras takes a moment; the cached
        // list (if any) shows at once and is refreshed behind it.
        onAboutToShow: {
            if (menu.cameras.length === 0)
                menu.camerasLoading = true
            if (typeof places.requestCameras === "function")
                places.requestCameras(menu.drive)
        }
        FolioMenuItem {
            shown: menu.camerasLoading && menu.cameras.length === 0
            enabled: false
            text: qsTr("Looking for cameras…")
        }
        FolioMenuItem {
            shown: !menu.camerasLoading && menu.cameras.length === 0
            enabled: false
            text: qsTr("No cameras found")
        }
        Instantiator {
            model: menu.cameras
            delegate: FolioMenuItem {
                required property var modelData
                text: modelData.label
                onTriggered: places.startWebcam(menu.drive, modelData.id)
            }
            onObjectAdded: (index, object) => webcamMenu.insertItem(index, object)
            onObjectRemoved: (index, object) => webcamMenu.removeItem(object)
        }
    }
    FolioMenuItem {
        shown: menu.android && menu.webcamOn
        text: qsTr("Stop Webcam")
        onTriggered: places.stopWebcam(menu.drive)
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
