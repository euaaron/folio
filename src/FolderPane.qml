import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// One folder pane: its path bar, problems banner and the files (grid,
// list or columns), with its own menu and dialogs. A window
// has one, or two side by side (Ctrl+Alt+N); each has its own folder,
// history, selection and preview through its own `backend` and `fileOps`.
// Keys act on the pane that was used last.
FocusScope {
    id: pane

    // The window this pane is in, for the state the panes share.
    readonly property var host: ApplicationWindow.window
    readonly property bool active: !!host && host.activePane === pane
    readonly property var paneBackend: backend
    readonly property var paneFileOps: fileOps
    property bool closable: false
    signal closeRequested()
    // Each sort order, for the sidebar's button and its menu, and for Ctrl+S
    // and Ctrl+Shift+S.
    readonly property var sortOrders: [
        { mode: "name", label: qsTr("Name"), glyph: "sort-name", tip: qsTr("Sorted by name") },
        { mode: "kind", label: qsTr("Kind"), glyph: "sort-kind", tip: qsTr("Sorted by kind") },
        { mode: "modified", label: qsTr("Newest"), glyph: "sort-newest", tip: qsTr("Newest first") },
        { mode: "oldest", label: qsTr("Oldest"), glyph: "sort-oldest", tip: qsTr("Oldest first") },
        { mode: "size", label: qsTr("Size"), glyph: "sort-size", tip: qsTr("Biggest first") }
    ]
    readonly property var currentSort: sortOrders.find(o => o.mode === backend.folder.sortMode) || sortOrders[0]
    // Ctrl+S and Ctrl+Shift+S, through the sort orders.
    function stepSort(by) {
        const i = sortOrders.findIndex(o => o.mode === backend.folder.sortMode)
        backend.chooseSort(sortOrders[(i + by + sortOrders.length) % sortOrders.length].mode)
        // The sort button is out at the sidebar's foot: the order chosen
        // from the keyboard is said over the files, where the eyes are.
        sortSaid.say(currentSort.glyph, currentSort.tip)
    }
    function toggleFoldersFirst() {
        backend.setFoldersFirst(!backend.folder.foldersFirst)
        sortSaid.say("folder", backend.folder.foldersFirst ? qsTr("Folders first") : qsTr("Folders mixed in"))
    }
    // How far this pane's path bar reaches left, over the sidebar, so the
    // first pane's path starts at the window's edge.
    property int barLeft: 0
    // The columns' details column, while it shows a file, for Tab to reach.
    readonly property var details: view.item && view.item.details ? view.item.details : null

    // Each pane has its own view. The window's own pane is the one
    // remembered between launches; the right pane of a split starts with
    // the view of the pane it was split from.
    property string viewMode: host ? host.viewMode : "columns"
    onViewModeChanged: if (host && !closable) host.viewMode = viewMode
    // How big the grid's tiles are, in steps (Ctrl+= / Ctrl+- / Ctrl+0, or
    // Ctrl+scroll), shared and remembered the same way as the view.
    property real zoom: host ? host.zoom : 1
    onZoomChanged: if (host && !closable) host.zoom = zoom
    readonly property var zoomSteps: [0.75, 1, 1.25, 1.5, 2]
    function zoomBy(step) {
        const at = zoomSteps.indexOf(zoom)
        zoom = zoomSteps[Math.max(0, Math.min(zoomSteps.length - 1, (at < 0 ? 1 : at) + step))]
    }
    function cycleView() {
        viewMode = viewMode === "columns" ? "list" : viewMode === "list" ? "grid" : "columns"
    }

    // The cursor's item, carried across a switch of view and a re-read of
    // the folder. By path: Recents can list two files of the same name.
    property string lastPath: ""
    property string loadedPath: ""
    // The search the loaded listing answered.
    property string loadedQuery: ""
    // Set when a click on empty space lets go of the cursor: a re-read or a
    // switch of view leaves it let go of, until it moves again or another
    // folder arrives.
    property bool cursorLetGo: false
    // While a text field has the keyboard (renaming, a password), single-key
    // and clipboard shortcuts stand aside so typing works.
    // Whether a path is being typed in the pane's bar.
    readonly property bool editingPath: pathBar.editing
    // Whether a modal dialog or the shortcuts overlay covers the pane.
    readonly property bool modalOpen: asking || (!!host && (!!host.helpVisible || !!host.chooserAsking))
    readonly property bool typing: modalOpen || pathBar.editing || pathBar.searchFocused || (!!host && !!host.chooserTyping)
    // Whether one of the pane's dialogs is up, waiting on an answer.
    readonly property bool asking: (!!dialogLoader.item && dialogLoader.item.visible)
                                || !!fileOps.clash.name
                                || backend.mounter.asking
    onAskingChanged: if (!asking) focusView()
    function showFileMenu(item, folder, anchor, at, openedWithShift) {
        fileMenuLoader.active = true
        fileMenuLoader.item.show(item, folder, anchor, at, openedWithShift === true)
    }
    function openDialog(qml, init) {
        if (dialogLoader.item && dialogLoader.item.visible)
            return
        dialogLoader.source = qml
        init(dialogLoader.item)
    }
    function openRename(target) { openDialog("RenameDialog.qml", d => d.open(target)) }
    function openNewFolder(folder) {
        if (!folder.startsWith("/")) {
            backend.showMessage(qsTr("Folders can't be made here."))
            return
        }
        openDialog("RenameDialog.qml", d => d.openNewFolder(folder))
    }
    function openConfirm(heading, body, button, onConfirm, erases) { openDialog("ConfirmDialog.qml", d => d.ask(heading, body, button, onConfirm, erases)) }
    function openFormat(disk) { openDialog("FormatDialog.qml", d => d.open(disk)) }
    function openDeviceInfo(drive) { openDialog("DeviceInfoDialog.qml", d => d.open(drive)) }
    function openPair(drive) { openDialog("PairDialog.qml", d => d.open(drive.pairEndpoint)) }
    function openWebcamSetup(name, labels, checked, present) { openDialog("WebcamSetupDialog.qml", d => d.open(name, labels, checked, present)) }
    // Other Application… in an item's Open With menu.
    function openOpenWith(path, mime) { openDialog("OpenWithDialog.qml", d => d.open(path, mime)) }
    // View and navigation shortcuts work from the path and search bars too,
    // standing aside only while a modal dialog or the shortcuts overlay is up.
    readonly property bool viewKeys: active && !modalOpen
    // Keys for the pane as a whole (undo, a new window, searching) work
    // wherever the keyboard is, except while typing; keys for its files only
    // while the files have it, not while Tab has put it in the sidebar or the
    // details, where Delete or Space would act on files out of the keyboard's sight.
    readonly property bool paneKeys: active && !typing
    // The details column is inside the pane, so the pane keeps the keyboard
    // while Tab has put it there.
    readonly property bool keys: paneKeys && activeFocus && !(details && details.hasKeyboard)
    // What file actions act on: everything selected, or the item under
    // the cursor when nothing is.
    function selectedPaths() {
        return backend.folder.selectedCount > 0 ? backend.folder.selectedPaths() : (current.path ? [current.path] : [])
    }
    // The cursor's row, for the details to read the files beside it ahead.
    readonly property int currentIndex: view.item ? view.item.currentIndex : -1
    // Held steady while Backend::go() updates folder and breadcrumbs so
    // PreviewPane and shortcuts never flash on a transient row 0.
    property var current: ({})
    Binding {
        target: pane
        property: "current"
        when: !backend.navigating
        restoreMode: Binding.RestoreNone
        value: {
            // Re-read when the folder changes underneath the selection.
            backend.folder.count
            const index = view.item ? view.item.currentIndex : -1
            return index >= 0 ? backend.folder.get(index) : ({})
        }
    }
    // An open preview stays on the selected item, followed once the
    // folder's loaded has put the cursor back on it: a re-read leaves
    // another item on the cursor's row for a moment. A plugin's item isn't
    // a file: the preview keeps what it showed last.
    onCurrentChanged: Qt.callLater(follow)
    function follow() { if (backend.previewing && current.path && current.kind !== "item") backend.followSelection(current.path) }

    // In the trash, Delete means for good (after asking), and there's
    // Restore and Empty Trash. Nothing is renamed or made there: an item
    // without its note (or under another name) can't be restored.
    readonly property bool inTrash: fileOps.inTrash(backend.path)
    // The read-only physical device this folder sits on, if any: its
    // banner offers to force write. Re-read when the devices or the
    // folder change.
    readonly property var readOnlyDevice: (places.devices, places.readOnlyDeviceAt(backend.path))
    property string forceReturnPath: ""
    function confirmForceWrite() {
        const device = pane.readOnlyDevice
        if (!device || !device.name)
            return
        pane.forceReturnPath = backend.path
        openConfirm(qsTr("Force write on %1?").arg(device.name),
                    qsTr("%1 mounted read-only, usually because its filesystem is marked dirty (an unclean Windows shutdown, say). Forcing it writable can corrupt the volume and lose data. The safe repair is chkdsk in Windows for NTFS. Force it only if you accept that risk.").arg(device.name),
                    qsTr("Try to force write"),
                    () => places.forceWrite(device, pane.forceReturnPath), true)
    }
    // Plugins' views list items, not files: there's nothing to copy, move,
    // rename, make, pin or preview there, only items to open.
    readonly property bool inView: backend.path.startsWith("plugin:")
    readonly property bool fileKeys: keys && !inView
    Binding { target: backend.folder; property: "items"; value: (plugins.views[backend.path] || {}).items || [] }
    // In a file chooser, only the files that fit the app's filter.
    Binding { target: backend.folder; property: "filter"; value: chooser ? chooser.patterns : [] }
    function deleteSelected() {
        const paths = pane.selectedPaths()
        // A GVfs mount (a phone, a camera) has no trash to move to, so
        // Delete there is the for-good kind, asking first like Shift+Delete.
        if (pane.inTrash || !fileOps.canTrash(paths))
            confirmDelete(paths)
        else
            fileOps.trash(paths)
    }
    function confirmDelete(paths) {
        if (paths.length === 0)
            return
        const name = paths[0].slice(paths[0].lastIndexOf("/") + 1)
        openConfirm(qsTr("Delete for good?"),
                    paths.length === 1 ? qsTr("%1 will be deleted permanently. This can't be undone.").arg(name)
                                       : qsTr("%Ln items will be deleted permanently. This can't be undone.", "", paths.length),
                    qsTr("Delete"), () => fileOps.deleteForever(paths))
    }
    function emptyTrash() {
        const count = fileOps.trashCount()
        if (count === 0)
            return
        openConfirm(qsTr("Empty the trash?"),
                    qsTr("%Ln items will be deleted permanently. This can't be undone.", "", count),
                    qsTr("Empty Trash"), () => fileOps.emptyTrash())
    }

    // Burn from an image's menu.
    function confirmBurn(path, drive) {
        const name = path.slice(path.lastIndexOf("/") + 1)
        openConfirm(qsTr("Burn %1?").arg(name),
                    qsTr("Burning %1 erases everything on %2. This can't be undone.").arg(name, drive.title),
                    qsTr("Burn"), () => fileOps.burn(path, drive.id), true)
    }

    // Whichever pane has the keyboard is the one keys and the sidebar
    // follow.
    onActiveFocusChanged: if (activeFocus && host) host.activePane = pane
    function focusView() { if (view.item) view.item.focusView() }
    // Rename… in a sidebar folder's menu.
    function renameFolder(path) { openRename({ path: path, isDir: true }) }
    // A place picked in the sidebar: the columns start at it.
    function startAt(path) { if (view.item && view.item.startAt) view.item.startAt(path) }

    // Pins a folder to the sidebar, or unpins it when it's pinned already.
    function togglePin(target) {
        if (places.isPinned(target)) {
            places.unpin(target)
            return
        }
        const problem = places.pin(target)
        if (problem.length > 0)
            backend.showMessage(problem)
    }

    Shortcut { sequence: "Space"; enabled: pane.fileKeys; onActivated: backend.togglePreview(pane.current.path || "") }
    Shortcut { sequences: [StandardKey.Copy]; enabled: pane.fileKeys; onActivated: fileOps.copy(pane.selectedPaths()) }
    // Ctrl+X alone: StandardKey.Cut is Shift+Delete too on Linux, which
    // deletes for good here.
    Shortcut { sequence: "Ctrl+X"; enabled: pane.fileKeys; onActivated: fileOps.cut(pane.selectedPaths()) }
    Shortcut { sequences: [StandardKey.Paste]; enabled: pane.fileKeys; onActivated: fileOps.paste(backend.path) }
    // "Yank": the selected path (or the folder's) as text, for a terminal.
    Shortcut { sequence: "Ctrl+Shift+C"; enabled: pane.fileKeys; onActivated: { const paths = pane.selectedPaths(); fileOps.yank(paths.length > 0 ? paths : [backend.path]) } }
    Shortcut { sequence: "Delete"; enabled: pane.fileKeys; onActivated: pane.deleteSelected() }
    // Shift+Delete skips the trash, after asking.
    Shortcut { sequence: "Shift+Del"; enabled: pane.fileKeys; onActivated: pane.confirmDelete(pane.selectedPaths()) }
    Shortcut { sequence: "F2"; enabled: pane.fileKeys && !pane.inTrash; onActivated: if (pane.current.path) pane.openRename(pane.current) }
    Shortcut { sequence: "Ctrl+Z"; enabled: pane.paneKeys; onActivated: fileOps.undo() }
    Shortcut { sequences: ["Ctrl+Shift+Z", "Ctrl+Y"]; enabled: pane.paneKeys; onActivated: fileOps.redo() }
    Shortcut { sequences: [StandardKey.SelectAll]; enabled: pane.keys; onActivated: backend.folder.selectAll() }
    // Escape stops file work under way; otherwise it dismisses a problem
    // the banner says, narrows a selection of several back to the cursor,
    // then ends a search.
    Shortcut { sequence: "Escape"; enabled: pane.keys && fileOps.busy.length > 0; onActivated: fileOps.cancel() }
    // The banner's buttons stay out of the keyboard's way, as Cancel does:
    // Escape stops the work under way, and with Shift, lets go of all that
    // waits behind it.
    Shortcut { sequence: "Shift+Escape"; enabled: pane.keys && (fileOps.queued || 0) > 0; onActivated: fileOps.clearQueue() }
    Shortcut {
        sequence: "Escape"
        enabled: pane.keys && fileOps.busy.length === 0
                 && (backend.message.length > 0 || backend.folder.selectedCount > 1
                     || backend.folder.query.length > 0 || backend.folder.narrow.length > 0)
        onActivated: {
            if (backend.message.length > 0)
                backend.dismissMessage()
            else if (backend.folder.selectedCount > 1)
                backend.folder.selectOnly(view.item ? view.item.currentIndex : -1)
            else
                pathBar.endSearch()
        }
    }
    Shortcut { sequence: "/"; enabled: pane.paneKeys && backend.path !== "recent:"; onActivated: pathBar.search() }
    // The right-click menu from the keyboard, beside the selected item.
    function showKeyFileMenu(openedWithShift) {
        const anchor = view.item && view.item.menuAnchor ? view.item.menuAnchor() : null
        pane.showFileMenu(pane.current.path ? pane.current : null, backend.path, anchor, null, openedWithShift)
    }
    Shortcut { sequences: ["Alt+Return", "Alt+Enter", "Menu"]; enabled: pane.keys; onActivated: pane.showKeyFileMenu(false) }
    Shortcut { sequence: "Shift+F10"; enabled: pane.keys; onActivated: pane.showKeyFileMenu(true) }
    Shortcut { sequence: "Ctrl+Shift+D"; enabled: pane.fileKeys && !pane.inTrash; onActivated: if (pane.current.path) fileOps.duplicate(pane.current.path) }
    Shortcut { sequences: [StandardKey.New]; enabled: pane.paneKeys; onActivated: backend.newWindow() }
    Shortcut { sequence: "Ctrl+Shift+N"; enabled: pane.fileKeys && !pane.inTrash; onActivated: pane.openNewFolder(backend.path) }
    // Works from the path and search fields too; pressed again in the path bar, it selects the path to replace.
    Shortcut { sequences: ["Ctrl+L", "Alt+D"]; enabled: pane.viewKeys; onActivated: pathBar.editPath() }
    // Pins the selected folder, or the folder being shown when a file is
    // selected; pressed again, unpins it.
    Shortcut { sequence: "Ctrl+P"; enabled: pane.viewKeys && !pane.inView; onActivated: pane.togglePin(pane.current.isDir ? pane.current.path : backend.path) }
    Shortcut { sequence: "Ctrl+1"; enabled: pane.viewKeys; onActivated: pane.viewMode = "columns" }
    Shortcut { sequence: "Ctrl+2"; enabled: pane.viewKeys; onActivated: pane.viewMode = "list" }
    Shortcut { sequence: "Ctrl+3"; enabled: pane.viewKeys; onActivated: pane.viewMode = "grid" }
    Shortcut { sequences: [StandardKey.ZoomIn, "Ctrl+="]; enabled: pane.viewKeys; onActivated: pane.zoomBy(1) }
    Shortcut { sequences: [StandardKey.ZoomOut]; enabled: pane.viewKeys; onActivated: pane.zoomBy(-1) }
    Shortcut { sequence: "Ctrl+0"; enabled: pane.viewKeys; onActivated: pane.zoom = 1 }
    Shortcut { sequences: ["Return", "Enter"]; enabled: pane.keys; onActivated: if (pane.current.path) backend.open(pane.current.path) }
    Shortcut { sequences: ["Backspace", "Alt+Up"]; enabled: pane.keys; onActivated: backend.goUp() }
    Shortcut { sequences: ["Alt+Left", "Back"]; enabled: pane.viewKeys; onActivated: backend.back() }
    Shortcut { sequences: ["Alt+Right", "Forward"]; enabled: pane.viewKeys; onActivated: backend.forward() }
    Shortcut { sequence: "Alt+Home"; enabled: pane.viewKeys; onActivated: backend.navigate(places.home) }
    Shortcut { sequence: "Ctrl+H"; enabled: pane.viewKeys; onActivated: backend.folder.showHidden = !backend.folder.showHidden }
    // Ctrl+S steps through the sort orders, Ctrl+Shift+S back; Ctrl+Alt+S
    // toggles folders first. With a modifier, so that S, like every letter,
    // is typed to narrow the folder.
    Shortcut { sequence: "Ctrl+S"; enabled: pane.viewKeys; onActivated: pane.stepSort(1) }
    Shortcut { sequence: "Ctrl+Shift+S"; enabled: pane.viewKeys; onActivated: pane.stepSort(-1) }
    Shortcut { sequence: "Ctrl+Alt+S"; enabled: pane.viewKeys; onActivated: pane.toggleFoldersFirst() }
    Shortcut { sequences: ["F5", "Refresh"]; enabled: pane.viewKeys; onActivated: { backend.folder.reload(); places.refresh(); plugins.refresh() } }
    // A letter or a digit typed over the files narrows the folder to the
    // items whose names have what's typed (see PathBar.narrowBy). Whatever
    // the view leaves (it takes the arrows and paging) comes up to here.
    Keys.onPressed: (event) => {
        if (!pane.keys || (event.modifiers & (Qt.ControlModifier | Qt.AltModifier | Qt.MetaModifier)))
            return
        if (backend.folder.startsNarrowing(event.text)) {
            pathBar.narrowBy(event.text)
            event.accepted = true
        }
    }

    // A drive being ejected can't be in use: a pane showing a folder on it
    // goes home, and its preview closes.
    Connections {
        target: places
        function onReleasing(root) {
            if (backend.path !== root && !backend.path.startsWith(root + "/"))
                return
            if (backend.previewing)
                backend.togglePreview("")
            backend.navigate(places.home)
        }
        // A force-write remount landed: the pane that asked comes back
        // to the folder it left.
        function onRemounted(root, returnPath) {
            if (!pane.forceReturnPath)
                return
            pane.forceReturnPath = ""
            backend.navigate(returnPath)
        }
    }

    Connections {
        target: backend
        function onPathChanged() {
            if (dialogLoader.item && dialogLoader.item.creating)
                dialogLoader.item.close()
        }
        function onSelectRequested(name) { if (view.item) view.item.select(backend.folder.indexOf(name), false) }
        function onSelectPathRequested(path) {
            const row = backend.folder.indexOfPath(path)
            if (view.item && row >= 0)
                view.item.select(row, false)
        }
        // Followed now, not later as a re-read is: the preview waits for the
        // new item before its next arrow.
        function onStepRequested(direction) { if (view.item) { view.item.stepRow(direction); pane.follow() } }
        function onActivateRequested() { if (pane.host) { pane.host.raise(); pane.host.requestActivate() } }
    }

    Connections {
        target: view.item
        function onContextMenu(item, folder, at) { pane.focusView(); pane.showFileMenu(item, folder, null, at) }
        function onCursorLetGo() { pane.cursorLetGo = true }
        // The cursor's item is remembered as the cursor moves, and once the
        // folder's loaded has placed it. Not when a re-read leaves the cursor
        // on its row while a new file pushes its item down: loaded then puts
        // it back on the item.
        function onCurrentIndexChanged() {
            if (backend.navigating)
                return
            const path = backend.folder.get(view.item.currentIndex).path
            if (path) {
                pane.lastPath = path
                pane.cursorLetGo = false
            }
        }
    }

    // Finished file work selects what it made (the pasted file, the new
    // folder, the new name): right away when the folder already lists it
    // (a long move's folder arrived long before the move was done),
    // otherwise once the folder has re-read.
    // Names sort by the language's alphabet, so a switch lists the folder
    // again.
    Connections {
        target: translator
        function onChanged() { backend.folder.reload() }
    }

    Connections {
        target: fileOps
        // A pinned folder's pin, or a folder hidden from Home, follows it
        // through a rename, and through undoing and redoing one.
        function onRenamed(from, to) { places.renamed(from, to) }
        function onDone(folder, name) {
            // Done inside a folder opened in place (the list's tree): its
            // item is found by its whole path, now or once the folder's
            // been read again.
            if (folder !== backend.path) {
                if (!backend.folder.expandable || !folder.startsWith(backend.path + "/"))
                    return
                const path = folder + "/" + name
                const inside = backend.folder.indexOfPath(path)
                if (inside >= 0 && view.item) {
                    view.item.select(inside, false)
                } else {
                    pane.lastPath = path
                    pane.cursorLetGo = false
                }
                return
            }
            const row = backend.folder.indexOf(name)
            if (row >= 0 && view.item)
                view.item.select(row, false)
            else
                backend.expectSelection(name)
        }
        function onFailed(message) { backend.showMessage(message) }
        function onNotice(notice) { backend.showNotice(notice) }
        // Work asked for takes the last problem's place in the banner: a
        // copy tried again isn't hidden under the one that failed. Only
        // what's asked for does: an extraction's problems stay said while
        // it goes on to place what it did unpack.
        function onAsked() { backend.dismissMessage() }
        function onActivateRequested() { if (pane.host) { pane.host.raise(); pane.host.requestActivate() } }
        // Work done (a folder of home's trashed, say) shows in the sidebar
        // at once, not at its next look in 15 seconds.
        // And the folders shown are counted again: what was put in one
        // isn't a change to this folder, which lists it.
        function onJobFinished() { places.refresh(); backend.folder.recount() }
        // A drive about to be formatted or burned is left first, by every
        // pane, and the sidebar shows it as it is afterwards.
        function onReleasing(root) { places.leave(root) }
        function onDrivesChanged() { places.refresh() }
    }

    Connections {
        target: backend.folder
        // Narrowed, the cursor goes to the first match, for Enter to open it;
        // no longer narrowed, it stays on the item it was on.
        function onNarrowChanged() {
            if (!view.item || backend.folder.path !== pane.loadedPath || backend.folder.query.length > 0)
                return
            pane.cursorLetGo = false
            view.item.select(backend.folder.narrow.length > 0 ? -1 : backend.folder.indexOfPath(pane.lastPath), false)
            const path = backend.folder.get(view.item.currentIndex).path
            if (path)
                pane.lastPath = path
        }
        // A folder arriving selects where we came from (or the first item);
        // the same folder re-read (a remembered listing refreshed, or files
        // changing on disk) keeps what was selected, and the cursor on its
        // item. When that's gone (trashed, or moved away), the cursor stays
        // on its row, so Delete pressed again takes the next item, not the
        // first.
        function onLoaded() {
            if (!view.item)
                return
            const leftBehind = backend.leftBehind()
            const leaveUnselected = backend.leaveUnselected()
            const pending = backend.takeSelection()
            const same = backend.folder.path === pane.loadedPath
            // A new search starts on its first result; ending one keeps the
            // cursor on what it found.
            const newSearch = backend.folder.query.length > 0
                            && backend.folder.query !== pane.loadedQuery
            pane.loadedPath = backend.folder.path
            pane.loadedQuery = backend.folder.query
            const row = backend.folder.indexOfPath(pane.lastPath)
            // A file chooser answering with the folder shown (saving, or
            // picking a folder) arrives with no cursor: one on a subfolder,
            // the first or the one just left, would look chosen, its
            // contents beside it in the columns, while the answer is the
            // folder shown. An item picked to show is still shown.
            const answersHere = !!chooser && chooser.mode !== "open"
            // Going up or back names the folder just left, whether or not it
            // had loaded; anything else pending was picked.
            const arrived = pending ? leftBehind : !same
            if (pending || !same)
                pane.cursorLetGo = false
            if ((answersHere || leaveUnselected) && arrived) {
                backend.folder.selectOnly(-1)
                view.item.letGo()
            } else if (pending)
                view.item.select(backend.folder.indexOf(pending), false)
            else if (!same || newSearch)
                view.item.select(-1, false)
            else if (answersHere && pane.lastPath.length > 0 && row < 0 && backend.folder.selectedCount === 0) {
                backend.folder.selectOnly(-1)
                view.item.letGo()
            } else if (!pane.cursorLetGo)
                view.item.select(row >= 0 ? row : Math.min(view.item.currentIndex, backend.folder.count - 1), true)
            // Remembered here too: put on the row it was already on, the
            // cursor doesn't signal a move, and an item from the folder
            // before would stay remembered.
            pane.lastPath = backend.folder.get(view.item.currentIndex).path || ""
        }
    }

    // Right-click menu is created lazily on first open so cold start and new
    // panes don't compile or instantiate its items ahead of time.
    Loader {
        id: fileMenuLoader
        active: false
        visible: false
        source: "FileMenu.qml"
    }
    Connections {
        target: fileMenuLoader.item
        function onRenameRequested(target) { pane.openRename(target) }
        function onNewFolderRequested(folder) { pane.openNewFolder(folder) }
        function onDeleteRequested(paths) { pane.confirmDelete(paths) }
        function onEmptyTrashRequested() { pane.emptyTrash() }
        function onPinRequested(path) { pane.togglePin(path) }
        function onBurnRequested(path, drive) { pane.confirmBurn(path, drive) }
        function onOpenWithRequested(path, mime) { pane.openOpenWith(path, mime) }
        function onDeviceInfoRequested(drive) { pane.openDeviceInfo(drive) }
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        // Room for the path bar, which is drawn on top so it can reach over
        // the sidebar.
        Item { Layout.fillWidth: true; implicitHeight: pathBar.implicitHeight }
        // Work that ends within a second, as most deletes and copies do,
        // never flashes the banner: what's under way shows once it has
        // taken a second. The timer starts when the work does, so progress
        // updates don't keep putting it off.
        Timer {
            id: slowWork
            interval: 1000
            readonly property string working: backend.busy || fileOps.busy
            property bool shown: false
            // Between one copy and the next that waited behind it, the
            // banner stays up briefly until the next begins, without holding
            // stale text while a clash is open or another pane blocks it.
            readonly property int queued: fileOps.queued || 0
            readonly property bool clashing: !!(fileOps.clash && fileOps.clash.name)
            property string last: ""
            function clear() {
                stop()
                queueGap.stop()
                shown = false
                last = ""
            }
            onWorkingChanged: {
                if (working) {
                    queueGap.stop()
                    last = working
                    if (!shown && !running)
                        start()
                } else if (queued === 0 || clashing) {
                    clear()
                } else {
                    queueGap.restart()
                }
            }
            onQueuedChanged: {
                if (queued === 0 && !working)
                    clear()
            }
            onClashingChanged: {
                if (clashing && !working)
                    clear()
            }
            onTriggered: shown = working.length > 0
        }
        Timer {
            id: queueGap
            interval: 150
            onTriggered: if (!slowWork.working) slowWork.clear()
        }
        // Problems and slow work are said in the window, not swallowed.
        Rectangle {
            id: statusBanner
            readonly property bool showingFileWork: fileOps.busy.length > 0 && bannerText.text === fileOps.busy
            readonly property bool showingWork: showingFileWork || (backend.busy.length > 0 && bannerText.text === backend.busy)
            readonly property real workProgress: showingFileWork && typeof fileOps.progress === "number" ? fileOps.progress : -1
            Layout.fillWidth: true
            implicitHeight: Math.max(Math.round(40 * theme.textScale),
                                     Math.ceil(bannerRow.implicitHeight) + (showingWork ? progressTrack.height + 4 : 4))
            visible: bannerText.text.length > 0
            clip: true
            color: backend.message.length > 0 || backend.folder.error.length > 0 ? Qt.alpha(theme.red, 0.14) : Qt.alpha(theme.accent, 0.10)

            // Subtle banner sweep behind determinate file work, reinforcing
            // the bar along the bottom edge.
            Rectangle {
                id: progressWash
                visible: statusBanner.showingWork && statusBanner.workProgress >= 0
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                width: Math.round(parent.width * Math.max(0, Math.min(1, statusBanner.workProgress)))
                color: Qt.alpha(theme.accent, 0.10)
                Behavior on width { enabled: progressWash.visible; NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
            }

            RowLayout {
                id: bannerRow
                anchors.fill: parent
                anchors.leftMargin: 24
                anchors.rightMargin: 12
                anchors.bottomMargin: statusBanner.showingWork ? progressTrack.height : 0
                FolioText {
                    id: bannerText
                    Layout.fillWidth: true
                    text: backend.message || backend.folder.error || (slowWork.shown ? slowWork.working || slowWork.last : "") || backend.notice
                    color: theme.brightForeground
                    elide: Text.ElideRight
                }
                // File work can be stopped where it's shown. A click leaves
                // the keyboard with the files, since the button goes once
                // the work stops.
                PlainButton {
                    visible: statusBanner.showingFileWork
                    focusPolicy: Qt.NoFocus
                    implicitHeight: Math.max(Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
                    text: qsTr("Cancel")
                    onClicked: fileOps.cancel()
                }
                IconButton {
                    visible: backend.message.length > 0
                    glyph: "close"
                    text: qsTr("Dismiss")
                    onClicked: backend.dismissMessage()
                }
            }

            // Progress bar along the bottom edge of the banner: determinate
            // when total bytes or items are known, sliding while measuring a
            // huge folder or running open-ended work.
            Item {
                id: progressTrack
                objectName: "progressBar"
                visible: statusBanner.showingWork
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: Math.max(3, Math.round(3 * theme.textScale))
                clip: true

                Rectangle {
                    anchors.fill: parent
                    color: Qt.alpha(theme.foreground, 0.12)
                }
                Rectangle {
                    id: progressFill
                    objectName: "progressFill"
                    visible: statusBanner.workProgress >= 0
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    anchors.left: parent.left
                    width: Math.round(parent.width * Math.max(0, Math.min(1, statusBanner.workProgress)))
                    color: theme.accent
                    Behavior on width { enabled: progressFill.visible; NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }
                }
                Rectangle {
                    id: indeterminateFill
                    objectName: "indeterminateFill"
                    visible: statusBanner.workProgress < 0
                    anchors.top: parent.top
                    anchors.bottom: parent.bottom
                    width: Math.round(parent.width * 0.28)
                    color: theme.accent
                    property real phase: 0
                    x: LayoutMirroring.enabled
                       ? Math.round(parent.width - (parent.width + width) * phase)
                       : Math.round((parent.width + width) * phase - width)
                    NumberAnimation on phase {
                        running: progressTrack.visible && indeterminateFill.visible
                        from: 0
                        to: 1
                        duration: 1400
                        loops: Animation.Infinite
                        easing.type: Easing.InOutSine
                    }
                }
            }
        }

        // A device that only mounted read-only (a dirty NTFS volume,
        // say) says so in light purple, with the dangerous way out
        // beside it: forcing write, confirmed first.
        Rectangle {
            id: readOnlyBanner
            Layout.fillWidth: true
            implicitHeight: Math.max(Math.round(40 * theme.textScale),
                                     Math.ceil(readOnlyRow.implicitHeight) + 8)
            visible: !!pane.readOnlyDevice && !!pane.readOnlyDevice.name
            clip: true
            color: Qt.tint(theme.background, Qt.alpha(theme.magenta, 0.32))
            RowLayout {
                id: readOnlyRow
                anchors.fill: parent
                anchors.leftMargin: 24
                anchors.rightMargin: 12
                spacing: 12
                FolioText {
                    Layout.fillWidth: true
                    text: pane.readOnlyDevice.type === "apfs"
                        ? qsTr("Mounted in read-only mode. APFS can't be written from Linux here.")
                        : qsTr("Mounted in read-only mode.")
                    color: theme.brightForeground
                    elide: Text.ElideRight
                }
                PlainButton {
                    // No write driver exists for APFS here, so there
                    // is nothing to force: the button stays away.
                    visible: pane.readOnlyDevice.type !== "apfs"
                    focusPolicy: Qt.NoFocus
                    implicitHeight: Math.max(Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
                    text: qsTr("Try to force write")
                    onClicked: pane.confirmForceWrite()
                }
            }
        }

        // What waits its turn behind the work under way, each to let go
        // of on its own before it starts. Up to three are listed; more
        // than that fold into a line that opens the whole queue, which
        // scrolls once it's taller than six rows, so a long queue never
        // takes the pane.
        ListView {
            id: queueList
            objectName: "queueList"
            readonly property var queue: fileOps.queue || []
            readonly property bool folds: queue.length > 3
            property bool open: false
            readonly property int rowHeight: Math.round(36 * theme.textScale)
            onFoldsChanged: if (!folds) open = false
            Layout.fillWidth: true
            implicitHeight: Math.min(Math.min(count, 6) * rowHeight, Math.max(rowHeight, Math.round(pane.height * 0.35)))
            visible: count > 0
            clip: true
            interactive: contentHeight > height
            boundsBehavior: Flickable.StopAtBounds
            ScrollBar.vertical: FolioScrollBar { }
            model: open || !folds ? queue : queue.slice(0, 2)
            delegate: Rectangle {
                id: queuedRow
                required property string modelData
                required property int index
                objectName: "queuedRow"
                width: queueList.width
                height: queueList.rowHeight
                color: Qt.alpha(theme.accent, 0.05)
                RowLayout {
                    anchors.fill: parent
                    anchors.leftMargin: 24
                    anchors.rightMargin: 12
                    FolioText {
                        Layout.fillWidth: true
                        text: qsTr("Next: %1").arg(queuedRow.modelData)
                        color: theme.secondaryForeground
                        elide: Text.ElideRight
                    }
                    IconButton {
                        glyph: "close"
                        glyphSize: 14
                        implicitWidth: Math.round(28 * theme.textScale)
                        implicitHeight: Math.round(28 * theme.textScale)
                        text: qsTr("Take out of the queue")
                        onClicked: fileOps.dequeue(queuedRow.index)
                    }
                }
            }
        }
        Rectangle {
            objectName: "queueFold"
            Layout.fillWidth: true
            implicitHeight: Math.max(queueList.rowHeight, Math.ceil(foldRow.implicitHeight) + 8)
            visible: queueList.folds
            color: foldMouse.containsMouse ? Qt.alpha(theme.accent, 0.10) : Qt.alpha(theme.accent, 0.05)
            Accessible.role: Accessible.Button
            Accessible.name: queueList.open ? qsTr("Show fewer") : qsTr("Show the whole queue")
            Accessible.onPressAction: queueList.open = !queueList.open
            MouseArea {
                id: foldMouse
                anchors.fill: parent
                hoverEnabled: true
                cursorShape: Qt.PointingHandCursor
                onClicked: queueList.open = !queueList.open
            }
            RowLayout {
                id: foldRow
                anchors.fill: parent
                anchors.leftMargin: 24
                anchors.rightMargin: 12
                spacing: 8
                Glyph {
                    name: "forward"
                    size: 14
                    rotation: queueList.open ? -90 : 90
                    color: theme.secondaryForeground
                }
                FolioText {
                    Layout.fillWidth: true
                    text: queueList.open ? qsTr("Show fewer") : qsTr("and %Ln more", "", Math.max(0, queueList.queue.length - 2))
                    color: theme.secondaryForeground
                    elide: Text.ElideRight
                }
                PlainButton {
                    focusPolicy: Qt.NoFocus
                    implicitHeight: Math.max(Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
                    text: qsTr("Clear queue")
                    onClicked: fileOps.clearQueue()
                }
            }
        }

        // The trash offers one thing: emptying it.
        Rectangle {
            Layout.fillWidth: true
            implicitHeight: Math.max(Math.round(48 * theme.textScale), Math.ceil(emptyTrashButton.implicitHeight) + 12)
            visible: pane.inTrash && backend.folder.count > 0
            color: Qt.alpha(theme.foreground, 0.04)
            PlainButton {
                id: emptyTrashButton
                anchors.centerIn: parent
                text: qsTr("Empty Trash")
                onClicked: pane.emptyTrash()
            }
        }

        Item { implicitHeight: 16 }

        // Columns, list or grid: each takes the folder's model and keeps the
        // pane's one selection. Loaded by URL so unused views aren't compiled
        // at cold start.
        Loader {
            id: view
            enabled: !pane.asking
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.leftMargin: pane.viewMode === "grid" ? 24 : pane.viewMode === "list" ? 20 : 0
            Layout.rightMargin: pane.viewMode === "columns" ? 0 : 24
            source: pane.viewMode === "list" ? "FolderList.qml"
                  : pane.viewMode === "columns" ? "FolderColumns.qml"
                  : "FolderGrid.qml"
            // A new view picks up the selection the old one had.
            onLoaded: {
                if (pane.viewMode === "columns")
                    item.detailsPane = pane
                item.zoom = Qt.binding(() => pane.zoom)
                if (pane.cursorLetGo)
                    item.letGo()
                else
                    item.select(backend.folder.indexOfPath(pane.lastPath), true)
                if (!pane.modalOpen && !(pane.host && pane.host.chooserTyping))
                    item.focusView()
            }

            // Files dropped on empty space land in this folder. The columns
            // take drops on each column themselves, for the folder it shows.
            FolderDrop {
                anchors.fill: parent
                z: -1
                enabled: pane.viewMode !== "columns"
                folder: backend.path
                items: view.item
            }

            // Empty-folder / search-empty notice for list and grid (columns show
            // their own per-column placeholders).
            FolioText {
                anchors.fill: parent
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
                elide: Text.ElideRight
                clip: true
                // A search says it's looking until it finds something, or is done.
                readonly property bool searching: backend.folder.loading && backend.folder.query.length > 0
                visible: pane.viewMode !== "columns" && backend.folder.count === 0
                      && (!backend.folder.loading || searching) && backend.folder.error.length === 0
                text: searching ? qsTr("Searching…")
                    : backend.folder.query || backend.folder.narrow
                      ? qsTr("Nothing matches “%1”").arg(backend.folder.query || backend.folder.narrow)
                    : plugins.views[backend.path] && plugins.views[backend.path].empty
                      ? plugins.views[backend.path].empty : qsTr("This folder is empty")
                color: theme.secondaryForeground
            }

            // The order just chosen from the keyboard (a sort order, or
            // folders first or not), for a moment, over the files' foot: its
            // icon and its name, as the sort button's tooltip and menu say
            // them. It takes no clicks and moves nothing. The sort menu
            // doesn't need it: what's picked there is in sight.
            Rectangle {
                id: sortSaid
                objectName: "sortSaid"
                property string glyph: ""
                property string text: ""
                function say(glyphName, words) {
                    glyph = glyphName
                    text = words
                    sortSaidFade.stop()
                    opacity = 1
                    sortSaidTimer.restart()
                }
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 24
                // Above the view, which the Loader makes after it: the files'
                // names would show through otherwise.
                z: 1
                clip: true
                // Never wider than the files: in a narrow pane (a split, or
                // large text) the words wrap rather than spill over the
                // sidebar or the pane beside.
                readonly property real room: Math.max(0, parent.width - 24)
                width: Math.min(sortSaidRow.implicitWidth + 32, room)
                height: sortSaidRow.implicitHeight + 18
                radius: theme.radius > 0 ? Math.min(height / 2, Math.round(16 * theme.textScale)) : 0
                // A tooltip's colors, as it says what the sort button's tooltip
                // does, set apart from the files behind it.
                color: theme.tooltipBackground
                border.width: 1
                border.color: Qt.alpha(theme.foreground, 0.16)
                opacity: 0
                visible: opacity > 0
                Row {
                    id: sortSaidRow
                    anchors.centerIn: parent
                    spacing: 10
                    Glyph {
                        id: sortSaidGlyph
                        anchors.verticalCenter: parent.verticalCenter
                        name: sortSaid.glyph
                        color: theme.tooltipForeground
                    }
                    FolioText {
                        objectName: "sortSaidText"
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(implicitWidth, Math.max(0, sortSaid.room - 32 - sortSaidGlyph.width - sortSaidRow.spacing))
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        horizontalAlignment: Text.AlignLeft
                        text: sortSaid.text
                        color: theme.tooltipForeground
                        size: 14
                    }
                }
                Timer {
                    id: sortSaidTimer
                    interval: 1200
                    onTriggered: sortSaidFade.start()
                }
                NumberAnimation on opacity {
                    id: sortSaidFade
                    objectName: "sortSaidFade"
                    running: false
                    to: 0
                    duration: 250
                }
            }

            // Ctrl+scroll over any view steps its size, as Ctrl+= and Ctrl+- do.
            // Sitting above the loaded view lets it take Ctrl+wheel before
            // nested scrollable columns do, while plain scrolling passes through.
            Item {
                anchors.fill: parent
                z: 1
                WheelHandler {
                    enabled: !pane.modalOpen
                    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                    acceptedModifiers: Qt.ControlModifier
                    // A touchpad sends many small deltas: a step per notch's worth
                    // (120), and nothing for an event that doesn't move up or down.
                    property real pending: 0
                    onWheel: (event) => {
                        // Every whole notch is a step; the rest waits for the next event.
                        pending += event.angleDelta.y
                        while (Math.abs(pending) >= 120) {
                            const step = pending > 0 ? 1 : -1
                            pane.zoomBy(step)
                            pending -= step * 120
                        }
                    }
                }
            }
        }
    }

    // Drawn over the window's top bar. It reaches back over the sidebar for
    // the first pane, so the path starts at the window's edge. Mirrored,
    // the sidebar is on the right.
    PathBar {
        id: pathBar
        x: LayoutMirroring.enabled ? 0 : -pane.barLeft
        width: pane.barLeft + pane.width
        onEditDone: pane.focusView()
        closable: pane.closable
        onCloseRequested: pane.closeRequested()
    }

    // What letting go of the files dragged over a folder would do: copy
    // or move, which Ctrl and Shift choose between.
    Rectangle {
        objectName: "dropHint"
        visible: !!fileOps.dropHint
        z: 10
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 24
        // A long folder name is cut short rather than let out of the pane.
        width: Math.max(0, Math.min(dropHintText.implicitWidth + 28, parent.width - 48))
        height: dropHintText.implicitHeight + 14
        radius: Math.min(height / 2, theme.radius)
        color: theme.background
        border.width: 1
        border.color: theme.accent
        FolioText {
            id: dropHintText
            anchors.centerIn: parent
            width: Math.max(0, parent.width - 28)
            horizontalAlignment: Text.AlignHCenter
            elide: Text.ElideMiddle
            text: fileOps.dropHint || ""
            color: theme.brightForeground
        }
    }

    // With two panes, a line along the top marks the one keys go to.
    Rectangle {
        visible: !!pane.host && pane.host.split
        y: pathBar.height - 1
        width: parent.width
        height: 2
        color: pane.active ? theme.accent : "transparent"
    }

    // The mouse's back and forward thumb buttons move through history, as in
    // a browser. Only those buttons are taken; every other click passes
    // through to what's underneath.
    MouseArea {
        anchors.fill: parent
        enabled: !pane.modalOpen
        acceptedButtons: Qt.BackButton | Qt.ForwardButton
        onPressed: mouse => mouse.button === Qt.BackButton ? backend.back() : backend.forward()
    }

    // Dialogs are loaded lazily on first use so cold start and new panes skip
    // creating hidden dialog trees. Closing hands the keyboard back via onAskingChanged.
    Loader {
        anchors.fill: parent
        active: backend.mounter.asking
        visible: active
        source: "MountPrompt.qml"
    }

    Loader {
        id: dialogLoader
        anchors.fill: parent
        visible: !!item
    }

    Loader {
        anchors.fill: parent
        active: !!fileOps.clash.name
        visible: active
        source: "ClashDialog.qml"
    }
}
