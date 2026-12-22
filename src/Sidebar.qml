import QtQuick
import Folio 1.0
import QtQuick.Controls
import QtQuick.Layouts
import "Format.js" as Format

// Home's folders, pinned folders, views, drives and plugins' sections. The one holding the current folder stays lit while you
// dig into it, so you always know which root you're under.
Rectangle {
    id: sidebar

    color: theme.background
    // A long sidebar scrolls inside itself instead of spilling over the
    // status bar below it.
    clip: true

    // Keyboard: Tab moves here from the files and back. ↑ ↓ move between
    // rows, ⏎ (or →, toward the files) opens one and hands the keyboard
    // back to the files, and Delete does what a row's ✕ does.
    property int cursor: 0
    // The pane the sidebar acts on, the one used last, its backend and its file work.
    property var pane
    property var target: pane ? pane.paneBackend : backend
    readonly property var targetFileOps: pane && pane.paneFileOps ? pane.paneFileOps : fileOps
    // Stand aside while the pane it acts on has a modal dialog open.
    enabled: !(pane && pane.asking)
    // A place picked here starts the columns at it, rather than at the folders above it.
    function go(path) {
        cancelPending(target)
        if (pane)
            pane.startAt(path)
        target.navigate(path)
    }
    function finish() {
        if (pane)
            pane.focusView()
    }
    // Drives listed but not mounted yet are mounted first, and opened once
    // they are (where they land is only known then), in the pane that asked
    // for them unless it navigated elsewhere in the meantime.
    property var pendingMounts: []
    // A destroyed QObject held inside a plain JS object remains truthy in QML,
    // while every property lookup on it returns undefined.
    function live(obj) { return !!obj && obj.objectName !== undefined }
    function cancelPending(forTarget) {
        const kept = []
        for (const m of pendingMounts) {
            if (!live(m.target) || m.target === forTarget) {
                if (live(m.target) && m.onLeft && m.target.pathChanged)
                    m.target.pathChanged.disconnect(m.onLeft)
            } else {
                kept.push(m)
            }
        }
        pendingMounts = kept
    }
    Component.onDestruction: {
        for (const m of pendingMounts)
            if (live(m.target) && m.onLeft && m.target.pathChanged)
                m.target.pathChanged.disconnect(m.onLeft)
        pendingMounts = []
    }
    function openDrive(drive) {
        if (drive.volume) {
            cancelPending(target)
            const t = target
            const id = drive.identity || ""
            const key = drive.volumeKey || ""
            const onLeft = () => cancelPending(t)
            if (live(t) && t.pathChanged)
                t.pathChanged.connect(onLeft)
            pendingMounts = pendingMounts.concat([{ volume: drive.volume, identity: id, volumeKey: key, pane: pane, target: t, onLeft: onLeft }])
            places.mount(drive.volume, id, key)
        } else {
            go(drive.path)
        }
    }

    // Something is being dragged over the sidebar (anywhere on it, rows
    // included), so the pin box shows.
    property int dropHovers: 0
    readonly property bool dragging: drop.containsDrag || dropHovers > 0 || pinDrop.containsDrag
    // Each plugin section's rows, then the row for its view.
    function sectionRows(section) { return section.view ? section.rows.concat([section.view]) : section.rows }
    readonly property var pluginRows: plugins.sections.reduce((all, section) => all.concat(sectionRows(section)), [])
    readonly property var rows: [].concat(places.places, places.pinned, places.views, places.devices, pluginRows)
    readonly property int pinnedAt: places.places.length
    readonly property int viewsAt: pinnedAt + places.pinned.length
    readonly property int devicesAt: viewsAt + places.views.length
    readonly property int pluginsAt: devicesAt + places.devices.length
    // Where a plugin section's rows start in `rows`.
    function sectionAt(index) {
        let at = pluginsAt
        for (let i = 0; i < index; ++i)
            at += sectionRows(plugins.sections[i]).length
        return at
    }
    // A plugin's row is lit anywhere inside what it opens.
    function inside(root) {
        const here = sidebar.target.path
        return root.length > 0 && (here === root || here.startsWith(root + "/"))
    }

    function focusSidebar() {
        // Start on the row for where we are (a plugin's item for anywhere
        // in what it opens), or the top.
        let at = 0
        for (let i = 0; i < rows.length; ++i)
            if (rows[i].root !== undefined ? inside(rows[i].root) : !!rows[i].path && rows[i].path === activePath)
                at = i
        cursor = at
        forceActiveFocus()
    }
    function activate(i) {
        const row = rows[i]
        if (!row)
            return
        if (row.root !== undefined)
            sidebar.target.open(row.path)
        else
            openDrive(row)
        finish()
    }
    function reveal(item) {
        const y = item.mapToItem(column, 0, 0).y
        if (y < flick.contentY)
            flick.contentY = Math.max(0, y - 20)
        // Going down, the row stops clear of the fade at the foot.
        else if (column.y + y + item.height > flick.contentY + flick.height - fade.height)
            flick.contentY = column.y + y + item.height - flick.height + fade.height
    }

    Keys.onUpPressed: cursor = Math.max(0, cursor - 1)
    Keys.onDownPressed: cursor = Math.min(rows.length - 1, cursor + 1)
    Keys.onReturnPressed: (event) => { if (!openDriveMenu(event)) activate(cursor) }
    Keys.onEnterPressed: (event) => { if (!openDriveMenu(event)) activate(cursor) }
    // The way to the files: left, when mirrored.
    Keys.onRightPressed: if (!LayoutMirroring.enabled) activate(cursor)
    Keys.onLeftPressed: if (LayoutMirroring.enabled) activate(cursor)
    Keys.onEscapePressed: finish()
    // A pinned folder is unpinned, a plugin's item taken off the sidebar.
    Keys.onDeletePressed: {
        const row = rows[cursor]
        if (cursor >= pinnedAt && cursor < viewsAt)
            places.unpin(row.path)
        else if (row && row.forgettable)
            plugins.forget(row.plugin, row.id)
    }
    // Rows taken away under the keyboard leave it on the last one.
    onRowsChanged: cursor = Math.max(0, Math.min(cursor, rows.length - 1))

    // Alt+⏎ (or the Menu key) on a drive, a folder of Home or Pinned, or
    // Recents opens its menu beside it; the files' menu stands aside for it.
    readonly property var keyedDrive: activeFocus && cursor >= devicesAt && cursor < pluginsAt
                                      ? driveRows.itemAt(cursor - devicesAt) : null
    readonly property var keyedPlace: !activeFocus ? null
                                    : cursor < pinnedAt ? homeRows.itemAt(cursor)
                                    : cursor < viewsAt ? pinRows.itemAt(cursor - pinnedAt) : null
    readonly property var keyedView: activeFocus && cursor >= viewsAt && cursor < devicesAt
                                    ? viewRows.itemAt(cursor - viewsAt)
                                    : null
    function menuKey(event) {
        return ((event.key === Qt.Key_Return || event.key === Qt.Key_Enter) && (event.modifiers & Qt.AltModifier))
            || event.key === Qt.Key_Menu || (event.key === Qt.Key_F10 && (event.modifiers & Qt.ShiftModifier))
    }
    Keys.onShortcutOverride: (event) => event.accepted = menuKey(event) &&
        (keyedDrive !== null || keyedPlace !== null ||
         (keyedView !== null && keyedView.modelData.icon === "recent"))
    // Return has its own handler, which Keys calls before this one.
    Keys.onPressed: (event) => event.accepted = openDriveMenu(event)
    function showPlaceMenu(row, isPinned, near, at, openedWithShift) {
        placeMenuLoader.active = true
        placeMenuLoader.item.show(row, isPinned, near, at, openedWithShift === true)
    }
    function showDriveMenu(row, near, at, modifiers) {
        driveMenuLoader.active = true
        driveMenuLoader.item.show(row, near, at,
                                  modifiers !== undefined && !!(modifiers & Qt.ControlModifier))
    }
    function openDriveMenu(event) {
        if (!menuKey(event))
            return false
        if (keyedDrive)
            showDriveMenu(keyedDrive.modelData, keyedDrive, null, event.modifiers)
        else if (keyedPlace)
            showPlaceMenu(keyedPlace.modelData, cursor >= pinnedAt, keyedPlace, null,
                          event.key === Qt.Key_F10 && !!(event.modifiers & Qt.ShiftModifier))
        else if (keyedView && keyedView.modelData.icon === "recent")
            showRecentMenu(keyedView)
        else
            return false
        return true
    }
    function showRecentMenu(near, at) {
        recentMenuLoader.active = true
        recentMenuLoader.item.show(near, at)
    }

    Loader {
        id: placeMenuLoader
        active: false
        visible: false
        source: "PlaceMenu.qml"
    }
    Connections {
        target: placeMenuLoader.item
        function onRenameRequested(path) { if (sidebar.pane) sidebar.pane.renameFolder(path) }
        function onDeleteRequested(path) { if (sidebar.pane) sidebar.pane.confirmDelete([path]) }
        function onTrashRequested(path) { sidebar.targetFileOps.trash([path]) }
        function onMovePinRequested(path, destination) { sidebar.movePin(path, destination) }
    }

    property Item draggedPin: null
    function pinAt(scenePosition) {
        if (!flick.contains(flick.mapFromItem(null, scenePosition)))
            return null
        const y = column.mapFromItem(null, scenePosition).y
        for (let i = 0; i < pinRows.count; ++i) {
            const row = pinRows.itemAt(i)
            if (!row)
                continue
            const bottom = row.y + row.height + (i + 1 < pinRows.count ? column.spacing : 0)
            if (y >= row.y && y < bottom)
                return row
        }
        return null
    }
    function movePin(path, destination) {
        const keepCursor = cursor >= pinnedAt && cursor < viewsAt && rows[cursor]?.path === path
        if (!places.movePin(path, destination) || !keepCursor)
            return
        const at = places.pinned.findIndex(pin => pin.path === path)
        if (at >= 0)
            cursor = pinnedAt + at
    }

    Loader {
        id: recentMenuLoader
        active: false
        visible: false
        source: "RecentMenu.qml"
    }
    Connections {
        target: recentMenuLoader.item
        function onClearRequested() { sidebar.target.clearRecents() }
    }

    Loader {
        id: driveMenuLoader
        active: false
        visible: false
        source: "DriveMenu.qml"
    }
    Connections {
        target: driveMenuLoader.item
        function onOpenRequested(drive) { sidebar.openDrive(drive); sidebar.finish() }
        function onFormatRequested(disk) { if (sidebar.pane) sidebar.pane.openFormat(disk) }
        function onInfoRequested(drive) { if (sidebar.pane) sidebar.pane.openDeviceInfo(drive) }
        function onPairRequested(drive) { if (sidebar.pane) sidebar.pane.openPair(drive) }
    }

    // The deepest place the current folder sits under.
    readonly property string activePath: {
        let best = ""
        const here = sidebar.target.path
        for (const list of [places.places, places.pinned, places.views, places.devices,
                            plugins.sections.filter(section => section.view).map(section => section.view)]) {
            for (const p of list) {
                if (p.path && p.path !== "/" && (here === p.path || here.startsWith(p.path + "/")) && p.path.length > best.length)
                    best = p.path
            }
        }
        return best
    }

    // Sidebar operations report their failures where the files are; an
    // unmounted drive picked here opens in the pane that asked for it.
    Connections {
        target: places
        function onFailed(message) { sidebar.target.showMessage(message) }
        function onMounted(volume, root, identity, volumeKey) {
            const kept = []
            const matched = []
            for (const m of sidebar.pendingMounts) {
                if (!sidebar.live(m.target))
                    continue
                const sameId = !identity || !m.identity || m.identity === identity
                const sameKey = !volumeKey || !m.volumeKey || m.volumeKey === volumeKey
                if (m.volume !== volume || !sameId || !sameKey) {
                    kept.push(m)
                } else {
                    if (m.onLeft && m.target.pathChanged)
                        m.target.pathChanged.disconnect(m.onLeft)
                    matched.push(m)
                }
            }
            sidebar.pendingMounts = kept
            if (!root)
                return
            for (const m of matched) {
                if (sidebar.live(m.target)) {
                    if (sidebar.live(m.pane))
                        m.pane.startAt(root)
                    m.target.navigate(root)
                }
            }
        }
    }

    component SectionLabel: FolioText {
        Layout.topMargin: 21
        Layout.leftMargin: 14
        Layout.bottomMargin: 6
        color: theme.secondaryForeground
        size: 11
        font.letterSpacing: 1.3
        font.capitalization: Font.AllUppercase
    }

    component PlaceRow: AbstractButton {
        id: row
        property string glyph
        property bool active: false
        property bool dimmed: false
        // Position in `sidebar.rows`, so the keyboard highlight and scroll-into-view
        // stay inside the row instead of repeating on every section.
        property int rowIndex: -1
        readonly property bool pointerHovered: row.hovered && InputMode.pointer
        readonly property bool focusedRow: rowIndex >= 0 && sidebar.activeFocus && sidebar.cursor === rowIndex
        readonly property bool keyed: focusedRow && InputMode.keyboard
        onFocusedRowChanged: if (focusedRow) sidebar.reveal(this)
        // Files dropped here go into this folder, or into the trash.
        property string dropPath
        property bool dropTrashes: false
        readonly property bool dropHover: rowDrop.containsDrag
        // Its highlight for the drag, which blinks before the row springs open.
        readonly property bool dropLit: rowDrop.lit
        property bool hoverCounted: false
        onDropHoverChanged: {
            if (dropHover === hoverCounted)
                return
            hoverCounted = dropHover
            sidebar.dropHovers += dropHover ? 1 : -1
        }
        Component.onDestruction: {
            if (hoverCounted) {
                hoverCounted = false
                sidebar.dropHovers--
            }
        }
        // Optional trailing close button (unpin, or remove a plugin's item), shown
        // while hovered or on the keyboard's row.
        property string dismissText
        signal dismissed()
        property string status
        property color statusColor
        // A quiet second line under the name, for what's too long to sit
        // beside it in the narrow sidebar.
        property string detail
        // Room at the row's far end (its left, when mirrored), for the dismiss
        // button over it. Padding isn't mirrored by itself.
        readonly property real endPadding: dismiss.visible ? dismiss.implicitWidth + 6 : 14
        // What a plugin says about this folder: a status, and an icon of
        // its own.
        readonly property var mark: dropPath.length > 0 ? plugins.marks[dropPath] : undefined

        Layout.fillWidth: true
        implicitHeight: detail.length > 0
                        ? Math.max(44, Math.round(40 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
                        : Math.max(34, Math.round(28 * theme.textScale), Math.ceil(implicitContentHeight) + 8)
        leftPadding: mirrored ? endPadding : 14
        rightPadding: mirrored ? 14 : endPadding
        hoverEnabled: true
        focusPolicy: Qt.NoFocus
        Accessible.name: text

        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: row.active || row.dropLit ? Qt.alpha(theme.accent, 0.16)
                 : row.pointerHovered && row.enabled ? Qt.alpha(theme.foreground, 0.06) : "transparent"
            border.width: row.dropLit ? 2 : row.keyed ? 1 : 0
            border.color: theme.accent
        }

        ItemDrop {
            id: rowDrop
            folder: row.dropPath
            trashes: row.dropTrashes
            ops: sidebar.targetFileOps
            onOpened: row.clicked()
        }
        contentItem: RowLayout {
            spacing: 14
            // Kept in its place, but empty, while the row shows a button
            // over it. A plugin's mark can give the row an icon of its own.
            Glyph {
                name: row.mark && row.mark.icon ? row.mark.icon : row.glyph
                opacity: !row.glyph ? 0 : row.dimmed && !row.pointerHovered && !row.keyed ? 0.65 : 1
                color: row.active ? theme.brightForeground
                     : row.dimmed && !row.pointerHovered && !row.keyed ? theme.secondaryForeground : theme.foreground
            }
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 2
                // Set, so that they're mirrored: left as they are, Latin
                // text would follow its own script and stay on the left.
                FolioText {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    text: row.text
                    elide: Text.ElideRight
                    color: row.active ? theme.brightForeground
                         : row.dimmed && !row.pointerHovered && !row.keyed ? theme.secondaryForeground : theme.foreground
                }
                FolioText {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignLeft
                    visible: row.detail.length > 0
                    text: row.detail
                    elide: Text.ElideRight
                    color: theme.secondaryForeground
                    size: 11
                }
            }
            FolioText {
                readonly property string said: row.mark ? row.mark.status : row.status
                visible: said.length > 0
                text: said
                color: !row.mark ? row.statusColor : row.mark.tone === "error" ? theme.red
                     : row.mark.tone === "warning" ? theme.yellow : theme.secondaryForeground
                size: 11
            }
        }
        IconButton {
            id: dismiss
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            implicitWidth: Math.round(28 * theme.textScale)
            implicitHeight: Math.round(28 * theme.textScale)
            visible: row.dismissText.length > 0 && (row.pointerHovered || pointerHovered || row.keyed)
            glyph: "close"
            text: row.dismissText
            onClicked: row.dismissed()
        }
    }

    // Notices a drag over the sidebar, to show the pin box; rows and the
    // box take the drop itself.
    DropArea {
        id: drop
        anchors.fill: parent
        keys: ["text/uri-list"]
    }

    // Once there's a pane for them to act on.
    Loader {
        id: viewButtons
        active: !!sidebar.pane
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 12
        sourceComponent: ViewButtons { pane: sidebar.pane }
    }

    // Rows scrolling off the bottom fade out above the buttons.
    Rectangle {
        id: fade
        z: 1
        anchors.left: flick.left
        anchors.right: flick.right
        anchors.bottom: flick.bottom
        height: 28
        gradient: Gradient {
            GradientStop { position: 0; color: Qt.alpha(sidebar.color, 0) }
            GradientStop { position: 1; color: sidebar.color }
        }
    }

    Flickable {
        id: flick
        anchors.fill: parent
        // A long sidebar scrolls to just above the buttons at its foot,
        // with room under the last row for the fade there.
        anchors.bottomMargin: viewButtons.item ? viewButtons.implicitHeight + viewButtons.anchors.bottomMargin * 2 : 0
        contentHeight: column.implicitHeight + 20 + fade.height
        clip: true
        acceptedButtons: Qt.NoButton
        boundsBehavior: Flickable.StopAtBounds

        ColumnLayout {
            id: column
            x: 12
            y: 20
            width: sidebar.width - 24
            spacing: 1

            // The section's label is home itself: click it to go there.
            SectionLabel {
                Layout.topMargin: 0
                text: qsTr("Home")
                color: sidebar.target.path === places.home ? theme.accent
                     : homeHover.hovered && InputMode.pointer ? theme.foreground : theme.secondaryForeground
                Accessible.role: Accessible.Button
                HoverHandler { id: homeHover; cursorShape: Qt.PointingHandCursor }
                TapHandler { onTapped: sidebar.go(places.home) }
            }
            Repeater {
                id: homeRows
                model: places.places
                PlaceRow {
                    id: homeRow
                    required property var modelData
                    required property int index
                    rowIndex: index
                    dropPath: modelData.path
                    text: modelData.name
                    glyph: modelData.icon
                    active: sidebar.activePath === modelData.path
                    onClicked: sidebar.go(modelData.path)
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        onTapped: (point) => sidebar.showPlaceMenu(homeRow.modelData, false, null, point.scenePosition)
                    }
                }
            }

            // Pinned folders from anywhere, kept in Folio's bookmarks. While a
            // folder is dragged over the sidebar, the section shows (even
            // empty) as the place to drop it.
            SectionLabel { text: qsTr("Pinned"); visible: places.pinned.length > 0 || sidebar.dragging }
            Repeater {
                id: pinRows
                model: places.pinned
                PlaceRow {
                    id: pinRow
                    required property var modelData
                    required property int index
                    rowIndex: sidebar.pinnedAt + index
                    dropPath: modelData.path
                    text: modelData.name
                    glyph: modelData.icon
                    active: sidebar.activePath === modelData.path
                    onClicked: sidebar.go(modelData.path)
                    dismissText: qsTr("Unpin")
                    onDismissed: places.unpin(pinRow.modelData.path)

                    readonly property Item pinOver: pinDrag.active ? sidebar.pinAt(pinDrag.centroid.scenePosition) : null
                    opacity: pinDrag.active ? 0.5 : 1
                    DragHandler {
                        id: pinDrag
                        enabled: places.pinned.length > 1
                        target: null
                        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                        cursorShape: Qt.ClosedHandCursor
                        onActiveChanged: sidebar.draggedPin = active ? pinRow : null
                        onGrabChanged: (transition, point) => {
                            if (transition !== PointerDevice.UngrabExclusive)
                                return
                            const destination = sidebar.pinAt(point.scenePosition)
                            // Reordering replaces the rows after the grab is released.
                            if (destination && destination !== pinRow)
                                Qt.callLater(sidebar.movePin, pinRow.modelData.path, destination.modelData.path)
                        }
                    }
                    Rectangle {
                        visible: sidebar.draggedPin !== null && sidebar.draggedPin !== pinRow
                                 && sidebar.draggedPin.pinOver === pinRow
                        width: parent.width
                        height: 2
                        y: visible && sidebar.draggedPin.index < pinRow.index ? parent.height - height : 0
                        color: theme.accent
                    }
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        onTapped: (point) => sidebar.showPlaceMenu(pinRow.modelData, true, null, point.scenePosition)
                    }
                }
            }
            Rectangle {
                Layout.fillWidth: true
                implicitHeight: Math.max(34, Math.round(28 * theme.textScale), Math.ceil(dropPinLabel.implicitHeight) + 10)
                visible: sidebar.dragging
                color: Qt.alpha(theme.accent, pinDrop.containsDrag ? 0.22 : 0.08)
                border.width: pinDrop.containsDrag ? 2 : 1
                border.color: theme.accent
                radius: Math.min(4, theme.radius)
                FolioText {
                    id: dropPinLabel
                    anchors.centerIn: parent
                    text: qsTr("Drop to pin")
                    color: theme.accent
                    size: 12
                }
                DropArea {
                    id: pinDrop
                    anchors.fill: parent
                    keys: ["text/uri-list"]
                    onDropped: (drop) => {
                        for (const path of fileOps.localPaths(drop.urls)) {
                            const problem = places.pin(path)
                            if (problem.length > 0)
                                sidebar.target.showMessage(problem)
                        }
                        drop.accept(drop.supportedActions & Qt.LinkAction ? Qt.LinkAction : drop.proposedAction)
                    }
                }
            }

            // Views: lists that aren't a folder of their own.
            SectionLabel { text: qsTr("Views") }
            Repeater {
                id: viewRows
                model: places.views
                PlaceRow {
                    id: viewRow
                    required property var modelData
                    required property int index
                    rowIndex: sidebar.viewsAt + index
                    dropTrashes: modelData.icon === "trash"
                    text: modelData.icon === "trash" ? qsTr("Trash") : qsTr("Recents")
                    glyph: modelData.icon
                    active: sidebar.activePath === modelData.path
                    onClicked: sidebar.go(modelData.path)
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        enabled: viewRow.modelData.icon === "recent"
                        onTapped: (point) => sidebar.showRecentMenu(null, point.scenePosition)
                    }
                }
            }

            // Each drive says how much is free under its name, where there's
            // room for it, and while it's hovered or has the keyboard its icon
            // becomes the button that ejects (or mounts) it. Right-clicked, it
            // has a menu of what else can be done to it.
            SectionLabel { text: qsTr("Devices"); visible: places.devices.length > 0 }
            Repeater {
                id: driveRows
                model: places.devices
                PlaceRow {
                    id: driveRow
                    required property var modelData
                    required property int index
                    // A device half mounted (an iPad with only one of its two
                    // volumes) still carries its volume, so a click completes
                    // it, but it is not unmounted: it opens, and can eject.
                    readonly property bool unmounted: !!modelData.volume && !modelData.path
                    readonly property bool mounting: !!modelData.volume
                        && ((places.mounting !== undefined && places.mounting[modelData.volume] !== undefined
                             && (!modelData.identity || places.mounting[modelData.volume].identity === modelData.identity)
                             && (!modelData.volumeKey || places.mounting[modelData.volume].volumeKey === modelData.volumeKey))
                            || sidebar.pendingMounts.some(m => m.volume === modelData.volume
                                                               && (!m.identity || !modelData.identity || m.identity === modelData.identity)
                                                               && (!m.volumeKey || !modelData.volumeKey || m.volumeKey === modelData.volumeKey)))
                    rowIndex: sidebar.devicesAt + index
                    dropPath: modelData.path
                    text: modelData.name
                    glyph: eject.visible || mounting ? "" : modelData.icon
                    active: !!modelData.path && sidebar.activePath === modelData.path
                    dimmed: unmounted && !eject.pointerHovered && !mounting
                    onClicked: sidebar.openDrive(modelData)
                    detail: {
                        translator.language // Re-read when the language (and so its digits) changes.
                        return modelData.free < 0 ? "" : Format.free(modelData.free)
                    }
                    TapHandler {
                        acceptedButtons: Qt.RightButton
                        onTapped: (point) => sidebar.showDriveMenu(driveRow.modelData, null,
                                                                   point.scenePosition,
                                                                   point.modifiers)
                    }
                    IconButton {
                        id: eject
                        // Where the drive's own icon is, centered on it.
                        anchors.left: parent.left
                        anchors.leftMargin: driveRow.leftPadding + Math.round(9 * theme.textScale) - width / 2
                        anchors.verticalCenter: parent.verticalCenter
                        implicitWidth: Math.round(28 * theme.textScale)
                        implicitHeight: Math.round(28 * theme.textScale)
                        visible: !driveRow.mounting && (driveRow.unmounted || driveRow.modelData.release !== "")
                                 && (driveRow.pointerHovered || pointerHovered || driveRow.keyed)
                        glyph: driveRow.unmounted ? "mount" : "eject"
                        text: driveRow.unmounted ? qsTr("Mount")
                            : (driveRow.modelData.release === "eject" ? qsTr("Eject") : qsTr("Unmount"))
                        onClicked: driveRow.unmounted
                            ? sidebar.openDrive(driveRow.modelData)
                            : places.eject(driveRow.modelData.path, driveRow.modelData.identity)
                    }
                    Spinner {
                        id: mountingSpinner
                        objectName: "mountSpinner"
                        anchors.centerIn: eject
                        visible: driveRow.mounting
                        color: theme.foreground
                    }
                }
            }

            // Plugins' sections: their items, or the ones opened lately,
            // then the row for the view of them all.
            Repeater {
                model: plugins.sections
                ColumnLayout {
                    id: section
                    required property var modelData
                    required property int index
                    readonly property int at: sidebar.sectionAt(index)
                    Layout.fillWidth: true
                    spacing: 1
                    SectionLabel { text: section.modelData.title }
                    Repeater {
                        model: section.modelData.rows
                        PlaceRow {
                            id: itemRow
                            required property var modelData
                            required property int index
                            rowIndex: section.at + index
                            dropPath: modelData.folder
                            text: modelData.name
                            glyph: modelData.icon
                            active: sidebar.inside(modelData.root)
                            onClicked: sidebar.target.open(modelData.path)
                            dismissText: modelData.forgettable ? qsTr("Remove from the sidebar") : ""
                            onDismissed: plugins.forget(itemRow.modelData.plugin, itemRow.modelData.id)
                        }
                    }
                    PlaceRow {
                        visible: !!section.modelData.view
                        rowIndex: section.at + section.modelData.rows.length
                        text: section.modelData.view ? section.modelData.view.name : ""
                        glyph: section.modelData.view ? section.modelData.view.icon : ""
                        active: sidebar.activePath === (section.modelData.view ? section.modelData.view.path : "")
                        // How many there are, quietly, in the language's digits.
                        status: {
                            translator.language // Re-read when the language (and so its digits) changes.
                            return section.modelData.view ? section.modelData.view.count.toLocaleString(Qt.locale(), "f", 0) : ""
                        }
                        statusColor: theme.secondaryForeground
                        onClicked: sidebar.go(section.modelData.view.path)
                    }
                }
            }
        }
    }
}
