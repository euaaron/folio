import QtQuick

// The right-click menu. On an item: Open, Open With (each app that can, and
// any other that takes a file or a folder), Preview, Rename, Duplicate,
// Copy, Cut, Paste Into, Copy Path, Compress, Extract (for archives), Make
// Executable (for one's own files), Burn (for disk images), plugins' own
// actions for it, Share (whatever plugins offer for it), Pin, Terminal,
// Trash. On empty space: Undo, Paste, New Folder,
// Copy Path, Terminal, hidden files. In the trash: Restore, Empty Trash and
// Delete…, without the entries that change files or plugins' actions. On a
// plugin's item: Open, and nothing for files. Entries show their keys, so
// the menu also teaches the shortcuts.
FolioMenu {
    id: fileMenu
    trackShift: true

    // What was clicked ({path, name, isDir}), or null for empty space.
    property var target: null
    // The folder the click happened in.
    property string folder

    signal renameRequested(var target)
    signal newFolderRequested(string folder)
    signal deleteRequested(var paths)
    signal emptyTrashRequested()
    signal pinRequested(string path)
    // A file, and its type (empty when the menu didn't read one), to open
    // in an app other than those that say they can.
    signal openWithRequested(string path, string mime)
    signal deviceInfoRequested(var drive)
    // A disk image, and the drive (from fileOps.burnTargets) to burn it to.
    signal burnRequested(string path, var drive)
    // In the trash the menu is about getting things back, or letting go.
    readonly property bool trashView: fileOps.inTrash(folder)
    // Plugins' views list items, which only open.
    readonly property bool forFiles: !folder.startsWith("plugin:")

    // Named for…, not on…: QML treats on… names as signal handlers, and an
    // onFolder beside the folder property never updated.
    readonly property bool forItem: !!target && target.path !== undefined
    readonly property bool forFolder: forItem && target.isDir === true
    // The item's type and its apps, resolved as the menu opens rather than on
    // a live binding to backend.details (so a closed menu never re-runs when
    // later selections change backend.details, and never falls back to
    // synchronous content sniffing on the UI thread).
    property string targetMime: ""
    property var apps: []
    // Opening an archive extracts it (as Backend::open does), so Open says
    // Extract; a file chooser picks it instead, and a plugin opens its own.
    readonly property bool extractsOnOpen: forItem && forFiles && !forFolder && !chooser && fileOps.canExtract([target.path])
                                           && !fileOps.inTrash(target.path)
    // A file or a folder opens in any app that takes one: a folder too, so
    // a project opens in an editor from here, and the dialog is there even
    // when no app claims the type.
    readonly property bool canOpenWith: forItem && forFiles && targetMime !== "inode/symlink"
    // A selected item in the folder being shown stands for the whole
    // selection, so Copy, Compress or Delete act on all of it. Computed as
    // the menu opens rather than on a binding to a stale item snapshot.
    property bool forSelection: false
    property var paths: []
    // One disk image, and the drives it could be burned to, asked of udisks
    // as the menu opens rather than on every binding.
    property bool canBurn: false
    property var burnTargets: []
    // Whether these are one's own files that can be made to run or not, and
    // whether they all run now, asked as the menu opens.
    property bool canRun: false
    property bool runs: false
    // The device whose root the empty space is in, if it is one (a
    // drive's mount point, a phone's, an Apple device's staging
    // folder), asked as the menu opens.
    property var deviceRow: ({})

    // Opens at the pointer (`at`, in the window), or (from the keyboard,
    // Alt+Return) beside the item it's about. When opened via Shift+F10,
    // ignore the Shift key that opened the menu until it is released and
    // pressed again.
    function show(clicked, where, near, at, ignoreInitialShift) {
        target = clicked
        folder = where
        targetMime = !forItem ? ""
                   : (backend.details.path === target.path && backend.details.mime)
                     || target.mime || (forFolder ? "inode/directory" : "application/octet-stream")
        apps = canOpenWith ? fileOps.appsFor(target.path, targetMime) : []
        forSelection = forItem && folder === backend.path && backend.folder.selectedCount > 1
                       && backend.folder.isSelected(backend.folder.indexOfPath(target.path))
        paths = !forItem ? [] : forSelection ? backend.folder.selectedPaths() : [target.path]
        syncShift(ignoreInitialShift)
        // Not in the trash, where the menu is about getting things back.
        actions = forItem && forFiles && !trashView ? plugins.actionsFor(paths) : []
        // Empty space among a plugin's items has nothing to offer.
        if (!forItem && !forFiles)
            return
        canBurn = forItem && forFiles && !trashView && !forSelection && fileOps.canBurn(target.path)
        burnTargets = canBurn ? fileOps.burnTargets(target.path) : []
        deviceRow = !forItem && forFiles && !trashView ? places.deviceAt(folder) : ({})
        canRun = forItem && forFiles && !trashView && fileOps.canSetExecutable(paths)
        runs = canRun && fileOps.executable(paths)
        // Submenus (Open With, Share, Burn) show only when they apply.
        // Menu makes their entries itself, so they're set here rather than
        // bound where they're declared. A plugin's own submenus are made
        // only when they apply, so they always show.
        for (let i = 0; i < count; ++i) {
            const entry = itemAt(i)
            if (entry && entry.subMenu)
                entry.shown = entry.subMenu === shareMenu ? canShare
                            : entry.subMenu === burnMenu ? canBurn
                            : entry.subMenu === openWithMenu ? canOpenWith : true
        }
        openAt(near, at)
    }

    // Names the change it undoes ("Undo Rename"), whichever window made it.
    FolioMenuItem {
        shown: !fileMenu.forItem && fileOps.undoName.length > 0
        text: fileOps.undoName
        keys: "Ctrl+Z"
        onTriggered: fileOps.undo()
    }
    MenuLine { shown: !fileMenu.forItem && fileOps.undoName.length > 0 }
    FolioMenuItem {
        shown: fileMenu.forItem && fileMenu.trashView
        text: fileMenu.forSelection ? qsTr("Restore %Ln Items", "", fileMenu.paths.length) : qsTr("Restore")
        onTriggered: fileOps.restore(fileMenu.paths)
    }
    // On an item too: the keyboard's menu is always on one, while there's
    // one in the trash.
    FolioMenuItem {
        shown: fileMenu.trashView
        text: qsTr("Empty Trash…")
        onTriggered: fileMenu.emptyTrashRequested()
    }
    FolioMenuItem {
        shown: fileMenu.forItem && fileMenu.targetMime !== "inode/symlink"
        // Names the app it opens in: "Open with Plain".
        readonly property string app: fileMenu.forItem && !fileMenu.forFolder ? fileOps.defaultAppName(fileMenu.targetMime) : ""
        //: %1 is the name of the app the file opens in, like "Plain".
        text: fileMenu.forFolder ? qsTr("Open Folder") : fileMenu.extractsOnOpen ? qsTr("Extract")
              : app ? qsTr("Open With %1").arg(app) : qsTr("Open")
        keys: "⏎"
        onTriggered: backend.open(fileMenu.target.path)
    }
    // Every app that says it can open this type, the default first.
    FolioMenu {
        id: openWithMenu
        title: qsTr("Open With")
        Instantiator {
            model: fileMenu.apps
            delegate: FolioMenuItem {
                required property var modelData
                text: modelData.isDefault ? qsTr("%1 (default)").arg(modelData.name) : modelData.name
                onTriggered: fileOps.openWith(fileMenu.target.path, modelData.id)
            }
            onObjectAdded: (index, object) => openWithMenu.insertItem(index, object)
            onObjectRemoved: (index, object) => openWithMenu.removeItem(object)
        }
        // The rest of what's installed, for a type an app doesn't claim but
        // can still read, or one no app claims at all.
        MenuLine { shown: fileMenu.apps.length > 0 }
        FolioMenuItem {
            text: qsTr("Other Application…")
            onTriggered: fileMenu.openWithRequested(fileMenu.target.path, fileMenu.targetMime)
        }
    }
    FolioMenuItem {
        shown: fileMenu.forItem && fileMenu.forFiles
        text: qsTr("Preview")
        keys: "Space"
        onTriggered: backend.togglePreview(fileMenu.target.path)
    }
    FolioMenuItem {
        shown: fileMenu.forFolder
        text: fileMenu.forFolder && places.isPinned(fileMenu.target.path) ? qsTr("Unpin") : qsTr("Pin")
        keys: "Ctrl+P"
        onTriggered: fileMenu.pinRequested(fileMenu.target.path)
    }
    // A folder of home's hidden from its sidebar section goes back there.
    FolioMenuItem {
        shown: fileMenu.forFolder && places.hiddenFromHome(fileMenu.target.path)
        text: qsTr("Show in Home")
        onTriggered: places.showInHome(fileMenu.target.path)
    }
    MenuLine { shown: fileMenu.forItem && fileMenu.forFiles }
    FolioMenuItem {
        shown: !fileMenu.trashView && fileMenu.forItem && fileMenu.forFiles
        text: qsTr("Rename…")
        keys: "F2"
        onTriggered: fileMenu.renameRequested(fileMenu.target)
    }
    FolioMenuItem {
        shown: !fileMenu.trashView && fileMenu.forItem && fileMenu.forFiles
        text: qsTr("Duplicate")
        keys: "Ctrl+Shift+D"
        onTriggered: fileOps.duplicate(fileMenu.target.path)
    }
    FolioMenuItem {
        shown: fileMenu.forItem && fileMenu.forFiles
        text: qsTr("Copy")
        keys: "Ctrl+C"
        onTriggered: fileOps.copy(fileMenu.paths)
    }
    FolioMenuItem {
        shown: !fileMenu.trashView && fileMenu.forItem && fileMenu.forFiles
        text: qsTr("Cut")
        keys: "Ctrl+X"
        onTriggered: fileOps.cut(fileMenu.paths)
    }
    FolioMenuItem {
        shown: !fileMenu.trashView && (!fileMenu.forItem || fileMenu.forFolder)
        text: fileMenu.forFolder ? qsTr("Paste Into Folder") : qsTr("Paste")
        keys: fileMenu.forItem ? "" : "Ctrl+V"
        enabled: fileOps.canPaste
        onTriggered: fileOps.paste(fileMenu.forItem ? fileMenu.target.path : fileMenu.folder)
    }
    FolioMenuItem {
        shown: fileMenu.forFiles
        text: qsTr("Copy Path")
        keys: "Ctrl+Shift+C"
        onTriggered: fileOps.yank(fileMenu.forItem ? fileMenu.paths : [fileMenu.folder])
    }
    FolioMenuItem {
        shown: !fileMenu.forItem && fileMenu.deviceRow.name !== undefined
        text: qsTr("Device Info…")
        onTriggered: fileMenu.deviceInfoRequested(fileMenu.deviceRow)
    }
    FolioMenuItem {
        shown: !fileMenu.forItem && !fileMenu.trashView
        text: qsTr("New Folder")
        keys: "Ctrl+Shift+N"
        onTriggered: fileMenu.newFolderRequested(fileMenu.folder)
    }
    // In the trash nothing an item gets below shows, so no line opens it.
    MenuLine { shown: fileMenu.forFiles && !(fileMenu.forItem && fileMenu.trashView) }
    // Archives are extracted, not compressed again.
    readonly property bool archives: !trashView && forItem && forFiles && fileOps.canExtract(paths)
    FolioMenuItem {
        shown: !fileMenu.trashView && fileMenu.forItem && fileMenu.forFiles && !fileMenu.archives
        text: qsTr("Compress")
        onTriggered: fileOps.compress(fileMenu.paths)
    }
    // Open says Extract already for one archive; this is for several.
    FolioMenuItem {
        shown: fileMenu.archives && !(fileMenu.extractsOnOpen && !fileMenu.forSelection)
        text: qsTr("Extract")
        onTriggered: fileOps.extract(fileMenu.paths)
    }
    FolioMenuItem {
        shown: fileMenu.canRun
        text: fileMenu.runs ? qsTr("Make Not Executable") : qsTr("Make Executable")
        onTriggered: fileOps.setExecutable(fileMenu.paths, !fileMenu.runs)
    }
    // Each USB stick or SD card the image could go on, those too small for
    // it listed but greyed out. Asked before anything's erased.
    FolioMenu {
        id: burnMenu
        title: qsTr("Burn")
        Repeater {
            model: fileMenu.burnTargets
            FolioMenuItem {
                required property var modelData
                text: modelData.text
                enabled: modelData.enabled
                onTriggered: fileMenu.burnRequested(fileMenu.target.path, modelData)
            }
        }
        FolioMenuItem {
            shown: fileMenu.burnTargets.length === 0
            text: qsTr("No USB drives or SD cards")
            enabled: false
        }
    }
    // What plugins offer for these, as it stands when the menu opens: their
    // own actions here, and under Share (a Dropbox link, Taildrop,
    // LocalSend). Each comes plain entries first, then submenus of a
    // plugin's items. With nothing to share, there's no Share.
    property var actions: []
    readonly property bool canShare: actions.some(action => action.menu === "share")
    // Menu's entries are numbered; plugins' actions go after Burn's.
    function afterBurn() {
        for (let i = 0; i < count; ++i)
            if (itemAt(i) && itemAt(i).subMenu === burnMenu)
                return i + 1
        return count
    }
    component ActionSubMenu: FolioMenu {
        id: targetsMenu
        required property var modelData
        title: modelData.label
        Repeater {
            model: targetsMenu.modelData.targets
            FolioMenuItem {
                required property var modelData
                text: modelData.name
                onTriggered: backend.perform(targetsMenu.modelData.plugin, targetsMenu.modelData.id, fileMenu.paths, modelData.id)
            }
        }
    }
    Instantiator {
        id: mainActions
        model: fileMenu.actions.filter(action => action.menu === "main" && !action.targets)
        delegate: FolioMenuItem {
            required property var modelData
            text: modelData.label
            onTriggered: backend.perform(modelData.plugin, modelData.id, fileMenu.paths)
        }
        onObjectAdded: (index, object) => fileMenu.insertItem(fileMenu.afterBurn() + index, object)
        onObjectRemoved: (index, object) => fileMenu.removeItem(object)
    }
    Instantiator {
        model: fileMenu.actions.filter(action => action.menu === "main" && !!action.targets)
        delegate: ActionSubMenu { }
        // Submenus go after the plain entries, whichever are made first.
        onObjectAdded: (index, object) => fileMenu.insertMenu(fileMenu.afterBurn() + mainActions.count + index, object)
        onObjectRemoved: (index, object) => fileMenu.removeMenu(object)
    }

    // The entries are made only while they apply, rather than hidden:
    // opening Share from the keyboard highlights its first entry, even a
    // hidden one, and Return would run it.
    FolioMenu {
        id: shareMenu
        title: qsTr("Share")
        Repeater {
            model: fileMenu.actions.filter(action => action.menu === "share" && !action.targets)
            FolioMenuItem {
                required property var modelData
                text: modelData.label
                onTriggered: backend.perform(modelData.plugin, modelData.id, fileMenu.paths)
            }
        }
    }
    Instantiator {
        model: fileMenu.actions.filter(action => action.menu === "share" && !!action.targets)
        delegate: ActionSubMenu { }
        onObjectAdded: (index, object) => shareMenu.addMenu(object)
        onObjectRemoved: (index, object) => shareMenu.removeMenu(object)
    }
    // On empty space, only where the folder shown is one to work in.
    FolioMenuItem {
        shown: !fileMenu.trashView && (fileMenu.forItem ? fileMenu.forFolder && fileMenu.forFiles
                                                       : fileMenu.folder.startsWith("/"))
        text: qsTr("Open Terminal Here")
        onTriggered: fileOps.openTerminal(fileMenu.forItem ? fileMenu.target.path : fileMenu.folder)
    }
    FolioMenuItem {
        shown: !fileMenu.forItem
        text: backend.folder.showHidden ? qsTr("Hide Hidden Files") : qsTr("Show Hidden Files")
        keys: "Ctrl+H"
        onTriggered: backend.folder.showHidden = !backend.folder.showHidden
    }
    MenuLine { shown: fileMenu.forItem && fileMenu.forFiles }
    // Moving to the trash and deleting for good are two things: Trash
    // (Delete) moves it there, where Restore in any file manager brings it
    // back, and with Shift held it becomes Delete… (Shift+Delete), which
    // deletes for good after asking. In the trash there's only the second.
    FolioMenuItem {
        readonly property bool forGood: fileMenu.shifted || fileMenu.trashView || !fileOps.canTrash(fileMenu.paths)
        shown: fileMenu.forItem && fileMenu.forFiles
        text: forGood ? qsTr("Delete…") : qsTr("Trash")
        keys: fileMenu.trashView || !fileOps.canTrash(fileMenu.paths) ? "Delete" : forGood ? "Shift+Delete" : "Delete"
        onTriggered: forGood ? fileMenu.deleteRequested(fileMenu.paths) : fileOps.trash(fileMenu.paths)
    }
}
