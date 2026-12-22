import QtQuick
import QtQuick.Shapes
import QtQuick.Window

// One family of line icons, drawn on a 24-unit grid with the same stroke and
// square ends, so places, toolbar and tiles all match. Strokes stay crisp at
// any size because the path is scaled, not the stroke. A plugin's own icon
// (the path of an SVG in its folder) is drawn by its shape in the same color.
Item {
    id: glyph

    property string name: "file"
    property color color: theme.foreground
    property real size: 18
    property real stroke: 1.6
    // UI glyphs follow the desktop text size; icons inside a pre-scaled art
    // box (such as grid tiles) or fixed hero previews opt out to avoid
    // scaling twice.
    property bool scaled: true
    readonly property real effectiveSize: scaled ? Math.round(size * theme.textScale) : size
    readonly property bool picture: name.endsWith(".svg")

    implicitWidth: effectiveSize
    implicitHeight: effectiveSize

    function circle(cx, cy, r) {
        return "M" + (cx - r) + " " + cy + "a" + r + " " + r + " 0 1 0 " + (2 * r) + " 0a" + r + " " + r + " 0 1 0 " + (-2 * r) + " 0"
    }

    // On themes that round windows, the icons' boxes round too.
    readonly property real r: theme.radius > 0 ? 2 : 0

    // A rectangle as a path, its corners rounded by `rad` (quadratic curves,
    // which the curve renderer draws natively).
    function box(x, y, w, h, rad) {
        if (rad <= 0)
            return "M" + x + " " + y + "h" + w + "v" + h + "h" + (-w) + "z"
        const x2 = x + w, y2 = y + h
        return "M" + (x + rad) + " " + y + "H" + (x2 - rad) + "Q" + x2 + " " + y + " " + x2 + " " + (y + rad)
             + "V" + (y2 - rad) + "Q" + x2 + " " + y2 + " " + (x2 - rad) + " " + y2
             + "H" + (x + rad) + "Q" + x + " " + y2 + " " + x + " " + (y2 - rad)
             + "V" + (y + rad) + "Q" + x + " " + y + " " + (x + rad) + " " + y + "Z"
    }
    // A page with a folded corner, rounded like the boxes.
    function page() {
        if (r <= 0)
            return "M6 3h8l4 4v14H6zM14 3v4h4"
        return "M8 3H14L18 7V19Q18 21 16 21H8Q6 21 6 19V5Q6 3 8 3ZM14 3v4h4"
    }
    function folderBox() {
        if (r <= 0)
            return "M3 6h7l2 2h9v11H3z"
        return "M3 8Q3 6 5 6H10L12 8H19Q21 8 21 10V17Q21 19 19 19H5Q3 19 3 17Z"
    }

    // Glyphs come with every row, tile and menu entry, so only the drawing
    // for this name is built. Any other name, "file" among them, is a page.
    readonly property string path: {
        switch (name) {
        case "documents": return page() + "M9 12h6M9 16h6"
        case "downloads": return "M12 4v11M7 10l5 5 5-5M4 20h16"
        case "pictures": return box(3, 5, 18, 14, r) + "M3 16l5-5 4 4 3-3 6 6" + circle(16, 9, 1.5)
        case "music": return "M9 17V5l11-2v12" + circle(6.5, 17, 2.5) + circle(17.5, 15, 2.5)
        case "videos": return box(3, 5, 18, 14, r) + "M10 9v6l5-3z"
        case "archive": return box(3, 4, 18, 16, r) + "M3 9h18M12 9v8M9.5 12h2.5M12 15h2.5"
        case "disc": return circle(12, 12, 9) + circle(12, 12, 2.5) + "M6.7 10.6A5.5 5.5 0 0 1 10.6 6.7M17.3 13.4A5.5 5.5 0 0 1 13.4 17.3"
        case "code": return "M8 8l-4 4 4 4M16 8l4 4-4 4M13.5 6l-3 12"
        case "spreadsheet": return box(3, 4, 18, 16, r) + "M3 9.5h18M3 14.5h18M9 9.5v10.5M15 9.5v10.5"
        case "presentation": return box(3, 4, 18, 12, r) + "M12 16v3M8 21l4-2 4 2M7.5 13v-2M12 13v-5M16.5 13v-3.5"
        case "font": return "M5.5 20L12 4l6.5 16M7.5 15h9M4 20h3.5M16.5 20h3.5"
        case "database": return "M4.5 6.5a7.5 2.5 0 1 0 15 0a7.5 2.5 0 1 0 -15 0M4.5 6.5v11M19.5 6.5v11M4.5 12a7.5 2.5 0 0 0 15 0M4.5 17.5a7.5 2.5 0 0 0 15 0"
        case "package": return "M12 3l8 4.5v9L12 21l-8-4.5v-9zM12 12l8-4.5M12 12v9M12 12L4 7.5"
        case "executable": return box(3, 4, 18, 16, r) + "M7 10l3 2.5L7 15M12 15h5"
        case "recent": return circle(12, 12, 9) + "M12 7v5l3 2"
        case "trash": return "M4 7h16M9 7V4h6v3M6 7l1 13h10l1-13"
        case "drive": return box(3, 6, 18, 12, r) + "M7 14h2"
        case "phone": return box(7, 3, 10, 18, r) + "M10.5 18h3"
        case "camera": return box(3, 8, 18, 12, r) + "M8 8l2-3h4l2 3" + circle(12, 14, 3)
        case "eject": return "M12 5l7 8H5zM5 18h14"
        case "mount": return "M12 14l7-8H5zM5 18h14"
        case "peer": return box(4, 4, 16, 11, r) + "M9 20h6M12 15v5"
        // Machines joined to one another: a network of them.
        case "tailnet": return circle(12, 5, 2.5) + circle(5, 18, 2.5) + circle(19, 18, 2.5) + "M10.8 7.2L6.2 15.8M13.2 7.2l4.6 8.6M7.5 18h9"
        case "folder": return folderBox()
        case "back": return "M15 6l-6 6 6 6"
        case "forward": return "M9 6l6 6-6 6"
        case "filter": return "M4 5h16l-6 7v6l-4 2v-8z"
        case "grid": return box(4, 4, 6, 6, r / 2) + box(14, 4, 6, 6, r / 2) + box(4, 14, 6, 6, r / 2) + box(14, 14, 6, 6, r / 2)
        case "list": return "M4 6h16M4 12h16M4 18h16"
        case "columns": return box(3, 4, 18, 16, r) + "M9 4v16M15 4v16"
        // One per sort order: a slim arrow on the left (down for the usual
        // direction, up for oldest first), and what it sorts by on the right,
        // kept apart so both read at toolbar size.
        case "sort-name": return "M6 4v16M3 17l3 3 3-3M12 11l3-7 3 7M13.2 8.4h3.6M12 14h6l-6 6h6"
        case "sort-kind": return "M6 4v16M3 17l3 3 3-3" + circle(16.5, 7.5, 3) + box(13.5, 14, 6, 6, r / 2)
        case "sort-newest": return "M6 4v16M3 17l3 3 3-3" + circle(16.5, 12, 5) + "M16.5 9v3.2l2.2 1.4"
        case "sort-oldest": return "M6 20V4M3 7l3-3 3 3" + circle(16.5, 12, 5) + "M16.5 9v3.2l2.2 1.4"
        case "sort-size": return "M6 4v16M3 17l3 3 3-3M12 6h9M12 12h6.5M12 18h4"
        case "play": return "M8 5v14l11-7z"
        case "pause": return "M8 5v14M16 5v14"
        case "open": return "M14 4h6v6M20 4l-9 9M18 14v6H4V6h6"
        case "audio": return "M4 10v4M8 7v10M12 4v16M16 8v8M20 11v2"
        case "check": return "M5 12l5 5 9-10"
        case "close": return "M6 6l12 12M18 6L6 18"
        default: return page()
        }
    }

    Loader {
        anchors.fill: parent
        active: glyph.picture
        sourceComponent: Image {
            source: "image://plugin-icon/" + String(glyph.color).slice(-6) + "/" + encodeURIComponent(glyph.name)
            sourceSize: Qt.size(glyph.effectiveSize * Screen.devicePixelRatio, glyph.effectiveSize * Screen.devicePixelRatio)
        }
    }

    Shape {
        anchors.fill: parent
        visible: !glyph.picture
        preferredRendererType: Shape.CurveRenderer

        ShapePath {
            strokeColor: glyph.color
            fillColor: "transparent"
            strokeWidth: glyph.stroke
            capStyle: theme.radius > 0 ? ShapePath.RoundCap : ShapePath.SquareCap
            joinStyle: theme.radius > 0 ? ShapePath.RoundJoin : ShapePath.MiterJoin
            scale: Qt.size(glyph.effectiveSize / 24, glyph.effectiveSize / 24)
            PathSvg { path: glyph.path }
        }
    }
}
