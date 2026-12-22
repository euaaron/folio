import QtQuick

// The menu of a drive in the sidebar: Mount, Eject (or Unmount, as its
// button does), for an Android phone Control Device (scrcpy, with the
// phone's screen on or off) and Use as Webcam (its cameras, streamed
// to a virtual webcam device), Device Info… (its partitions, their
// sizes and free space), and Format… for a stick, card or other drive
// plugged in that udisks knows, as long as it doesn't hold the system.
FolioMenu {
    // Not `menu`: FolioMenu's own root id is `menu`, and inside the
    // webcam Instantiator's delegate that inner id wins, leaving
    // `menu.drive` undefined and startWebcam never called.
    id: driveMenu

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
            if (!driveMenu.android)
                return
            driveMenu.cameras = list
            driveMenu.camerasLoading = false
        }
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
    FolioMenu {
        id: webcamMenu
        title: qsTr("Use as Webcam")
        // Asking the phone its cameras takes a moment; the cached
        // list (if any) shows at once and is refreshed behind it.
        onAboutToShow: {
            if (driveMenu.cameras.length === 0)
                driveMenu.camerasLoading = true
            if (typeof places.requestCameras === "function")
                places.requestCameras(driveMenu.drive)
        }
        FolioMenuItem {
            shown: driveMenu.camerasLoading && driveMenu.cameras.length === 0
            enabled: false
            text: qsTr("Looking for cameras…")
        }
        FolioMenuItem {
            shown: !driveMenu.camerasLoading && driveMenu.cameras.length === 0
            enabled: false
            text: qsTr("No cameras found")
        }
        Instantiator {
            model: driveMenu.cameras
            delegate: FolioMenuItem {
                required property var modelData
                text: modelData.label
                onTriggered: places.startWebcam(driveMenu.drive, modelData.id)
            }
            onObjectAdded: (index, object) => webcamMenu.insertItem(index, object)
            onObjectRemoved: (index, object) => webcamMenu.removeItem(object)
        }
    }
    FolioMenuItem {
        shown: driveMenu.android && driveMenu.webcamOn
        text: qsTr("Stop Webcam")
        onTriggered: places.stopWebcam(driveMenu.drive)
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
