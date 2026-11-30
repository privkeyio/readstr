import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

// All articles, Unread, and Starred, then the saved views, made here or
// synced from the web app, when there are any, then the tags the feeds
// carry, when there are any, then the feeds by category, each category with
// the color and icon the web app gave it, with unread counts, a mark on
// Nostr authors, and the last refresh error of each feed (or, for a Nostr
// author, a quieter note when the refresh missed something).
// A view with rules that cannot be applied here says so, and one whose
// source cannot be told here is shown disabled. A right click on a view,
// even a disabled one, edits, moves, or deletes it; on a feed, besides
// refreshing or unsubscribing, moves it to a category or edits its tags;
// and on a category's heading or a tag, renames or deletes it. A category's
// heading selects its feeds' articles, as a tag does.
Rectangle {
    id: pane

    // The tips name what a view holds, which comes from a relay, so they
    // are plain text: the default tip would take markup in it as rich text.
    component PlainToolTip: ToolTip {
        id: tip
        delay: 500
        contentItem: Text {
            text: tip.text
            textFormat: Text.PlainText
            font: tip.font
            wrapMode: Text.Wrap
            // Light on Material's dark tooltip, whatever the theme's
            // foreground, which the tooltip's own Material.foreground follows.
            color: "white"
        }
    }

    property bool active: false
    readonly property bool menuOpen: appMenu.visible || feedMenu.visible || viewMenu.visible || categoryMenu.visible
                                     || tagMenu.visible
    readonly property color errorColor: Material.color(Material.Red, Material.theme === Material.Light ? Material.Shade700 : Material.Shade300)

    // Qt Quick Controls menus take their width from the background alone and
    // elide longer labels, so each menu is as wide as its widest item, up to
    // half the window, which leaves room for the longest translations.
    function menuWidth(menu) {
        let widest = 0
        for (let i = 0; i < menu.count; ++i) {
            const item = menu.itemAt(i)
            if (item)
                widest = Math.max(widest, item.implicitWidth)
        }
        return Math.max(220, Math.min(widest + menu.leftPadding + menu.rightPadding, pane.Window.width / 2))
    }

    signal activated()
    signal addRequested()
    signal unsubscribeRequested(var feedId, string feedTitle)
    signal helpRequested()
    signal syncRequested()
    signal settingsRequested()
    signal filtersRequested()
    signal newViewRequested()
    signal saveSourceRequested()
    signal editViewRequested(string viewId)
    signal deleteViewRequested(string viewId, string viewName)
    signal moveFeedRequested(var feedId, string feedTitle)
    signal feedTagsRequested(var feedId, string feedTitle)
    // A category by the name the library keeps, and as it shows.
    signal renameCategoryRequested(string category, string title)
    signal deleteCategoryRequested(string category, string title)
    signal renameTagRequested(string tag)
    signal deleteTagRequested(string tag)

    color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.03))

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        RowLayout {
            Layout.fillWidth: true
            Layout.preferredHeight: 48
            Layout.leftMargin: 14
            Layout.rightMargin: 4
            spacing: 0

            Label {
                Layout.fillWidth: true
                text: "Readstr"
                textFormat: Text.PlainText
                elide: Text.ElideRight
                font.pixelSize: 16
                font.weight: Font.DemiBold
            }

            ToolButton {
                text: "+"
                font.pixelSize: 20
                focusPolicy: Qt.NoFocus
                Accessible.name: qsTr("Add a feed")
                Material.roundedScale: theme.radius
                ToolTip.visible: hovered
                ToolTip.text: qsTr("Add a feed (Ctrl+N)")
                onClicked: pane.addRequested()
            }

            ToolButton {
                text: "⋮"
                font.pixelSize: 18
                focusPolicy: Qt.NoFocus
                Accessible.name: qsTr("More")
                Material.roundedScale: theme.radius
                ToolTip.visible: hovered && !appMenu.visible
                ToolTip.text: qsTr("More")
                onClicked: appMenu.popup()

                Menu {
                    id: appMenu
                    objectName: "appMenu"
                    implicitWidth: pane.menuWidth(appMenu)
                    Material.roundedScale: theme.radius
                    background: Rectangle {
                        radius: Math.min(4, theme.radius)
                        color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.08))
                        border.color: Qt.alpha(theme.foreground, 0.15)
                        border.width: 1
                    }
                    MenuItem { text: qsTr("Refresh all feeds"); enabled: !backend.refreshing; onTriggered: backend.refreshAll() }
                    MenuItem { text: qsTr("Mark everything in the view read"); onTriggered: backend.markViewRead() }
                    MenuItem { text: qsTr("Undo"); enabled: backend.canUndo; onTriggered: backend.undo() }
                    MenuItem { text: qsTr("Redo"); enabled: backend.canRedo; onTriggered: backend.redo() }
                    MenuSeparator {}
                    MenuItem { text: qsTr("Import OPML…"); onTriggered: backend.importOpml() }
                    MenuItem { text: qsTr("Export OPML…"); onTriggered: backend.exportOpml() }
                    MenuItem { text: qsTr("Sync with Nostr…"); onTriggered: pane.syncRequested() }
                    MenuItem { text: qsTr("Filters…"); onTriggered: pane.filtersRequested() }
                    MenuItem { text: qsTr("New view…"); enabled: backend.viewCount < backend.maxViews; onTriggered: pane.newViewRequested() }
                    MenuItem { text: qsTr("Save this source as a view…"); enabled: backend.canSaveSourceAsView && backend.viewCount < backend.maxViews; onTriggered: pane.saveSourceRequested() }
                    MenuSeparator {}
                    MenuItem { text: qsTr("Settings…"); onTriggered: pane.settingsRequested() }
                    MenuItem { text: qsTr("Keyboard shortcuts"); onTriggered: pane.helpRequested() }
                }
            }
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: backend.sources
            currentIndex: backend.sourceIndex
            keyNavigationEnabled: false
            boundsBehavior: Flickable.StopAtBounds
            bottomMargin: 8
            onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)
            ScrollBar.vertical: ScrollBar {}

            delegate: Item {
                id: row
                required property int index
                required property string kind
                required property var feedId
                required property string title
                required property string category
                required property int unread
                required property string lastError
                required property bool selectable
                required property bool nostr
                required property bool incomplete
                required property string viewId
                required property string icon
                required property var unsupported
                required property bool unknownSource
                required property string categoryColor

                readonly property bool selected: index === backend.sourceIndex
                readonly property bool header: kind === "category" || kind === "views" || kind === "tags"

                width: ListView.view.width
                height: header ? 36 : (lastError !== "" || incomplete ? 50 : 34)

                Rectangle {
                    anchors.fill: parent
                    anchors.leftMargin: 6
                    anchors.rightMargin: 6
                    anchors.topMargin: 1
                    anchors.bottomMargin: 1
                    radius: Math.min(4, theme.radius)
                    // A category's heading can be selected too, and shows so.
                    objectName: "sourceHighlight"
                    visible: (!row.header || row.selectable) && (row.selected || (hover.hovered && row.selectable))
                    color: row.selected ? Qt.alpha(theme.accent, pane.active ? 0.28 : 0.16) : Qt.alpha(theme.foreground, 0.06)
                }

                RowLayout {
                    visible: row.header
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: 16
                    anchors.rightMargin: 16
                    anchors.bottomMargin: 6
                    spacing: 6

                    // The category's color from the web app, which
                    // Sync::safeColor() has made a plain #rrggbb.
                    Rectangle {
                        objectName: "categoryColor"
                        visible: row.kind === "category" && row.categoryColor !== ""
                        Layout.preferredWidth: 8
                        Layout.preferredHeight: 8
                        Layout.alignment: Qt.AlignVCenter
                        radius: 4
                        color: row.categoryColor !== "" ? row.categoryColor : "transparent"
                    }

                    Label {
                        objectName: "sourceHeading"
                        Layout.fillWidth: true
                        text: row.kind === "views" ? qsTr("Views")
                            : row.kind === "tags" ? qsTr("Tags")
                            : row.category === "" ? qsTr("Feeds")
                            : row.icon !== "" ? row.icon + " " + row.title
                            : row.title
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        font.capitalization: Font.AllUppercase
                        opacity: row.selected ? 0.9 : 0.55
                    }
                }

                ColumnLayout {
                    visible: !row.header
                    opacity: row.unknownSource ? 0.45 : 1
                    anchors.fill: parent
                    anchors.leftMargin: 16
                    anchors.rightMargin: 14
                    spacing: 0

                    RowLayout {
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignVCenter
                        spacing: 8

                        Label {
                            Layout.fillWidth: true
                            text: row.kind === "all" ? qsTr("All articles")
                                : row.kind === "unread" ? qsTr("Unread")
                                : row.kind === "starred" ? qsTr("Starred")
                                : row.kind === "tag" ? "#" + row.title
                                : row.icon !== "" ? row.icon + " " + row.title
                                : row.title
                            textFormat: Text.PlainText
                            elide: Text.ElideRight
                            // A title with a line break must not grow the row.
                            maximumLineCount: 1
                            font.weight: row.kind === "feed" || row.kind === "view" || row.kind === "tag"
                                ? Font.Normal : Font.DemiBold
                        }

                        // The view lists more here than in the web app:
                        // which of its rules are left out is in the tip.
                        Label {
                            objectName: "viewUnsupported"
                            visible: row.unsupported.length > 0 && !row.unknownSource
                            text: qsTr("Partial")
                            textFormat: Text.PlainText
                            font.pixelSize: 10
                            font.weight: Font.DemiBold
                            opacity: 0.5

                            HoverHandler { id: unsupportedHover }
                            PlainToolTip {
                                visible: unsupportedHover.hovered
                                text: qsTr("Some rules of this view are not supported here, so they are left out: %1").arg(row.unsupported.join(", "))
                            }
                        }

                        Label {
                            visible: row.nostr
                            text: qsTr("Nostr")
                            textFormat: Text.PlainText
                            font.pixelSize: 10
                            font.weight: Font.DemiBold
                            opacity: 0.5
                            ToolTip.visible: nostrHover.hovered
                            ToolTip.delay: 500
                            ToolTip.text: qsTr("A Nostr author's articles and videos")

                            HoverHandler { id: nostrHover }
                        }

                        Rectangle {
                            visible: row.lastError !== ""
                            Layout.preferredWidth: 8
                            Layout.preferredHeight: 8
                            radius: 4
                            color: pane.errorColor
                        }

                        Rectangle {
                            visible: row.unread > 0
                            Layout.preferredHeight: 20
                            Layout.preferredWidth: Math.max(20, countLabel.implicitWidth + 12)
                            radius: Math.min(10, theme.radius)
                            color: row.kind === "starred" ? Qt.alpha(theme.foreground, 0.12) : Qt.alpha(theme.accent, 0.22)

                            Label {
                                id: countLabel
                                anchors.centerIn: parent
                                text: {
                                    translator.language
                                    return row.unread.toLocaleString(Qt.locale(), 'f', 0)
                                }
                                textFormat: Text.PlainText
                                font.pixelSize: 11
                                font.weight: Font.DemiBold
                            }
                        }
                    }

                    Label {
                        visible: row.lastError !== ""
                        Layout.fillWidth: true
                        text: row.lastError
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        font.pixelSize: 11
                        color: pane.errorColor
                    }

                    // Not an error: the refresh worked, but a relay was
                    // silent or a limit cut the answers short.
                    Label {
                        visible: row.incomplete
                        Layout.fillWidth: true
                        text: qsTr("Refresh incomplete")
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        maximumLineCount: 1
                        font.pixelSize: 11
                        opacity: 0.6
                        ToolTip.visible: incompleteHover.hovered
                        ToolTip.delay: 500
                        ToolTip.text: qsTr("The last refresh did not hear from every relay, or stopped at a limit, so some articles may be missing. The next refresh asks for them again.")

                        HoverHandler { id: incompleteHover }
                    }
                }

                HoverHandler { id: hover }

                PlainToolTip {
                    objectName: "viewUnknownSource"
                    visible: row.unknownSource && hover.hovered
                    text: qsTr("This view targets a feed or category that this app can't identify yet")
                }

                MouseArea {
                    anchors.fill: parent
                    enabled: row.selectable || row.kind === "view"
                    acceptedButtons: Qt.LeftButton | Qt.RightButton
                    onClicked: (mouse) => {
                        if (row.selectable) {
                            backend.selectSource(row.index)
                            pane.activated()
                        }
                        if (mouse.button === Qt.RightButton && row.kind === "feed") {
                            feedMenu.feedId = row.feedId
                            feedMenu.feedTitle = row.title
                            feedMenu.nostr = row.nostr
                            feedMenu.popup(row, mouse.x, mouse.y)
                        } else if (mouse.button === Qt.RightButton && row.kind === "view") {
                            viewMenu.viewId = row.viewId
                            viewMenu.viewName = row.title
                            viewMenu.popup(row, mouse.x, mouse.y)
                        } else if (mouse.button === Qt.RightButton && row.kind === "category" && row.category !== "") {
                            categoryMenu.category = row.category
                            categoryMenu.categoryTitle = row.title
                            categoryMenu.popup(row, mouse.x, mouse.y)
                        } else if (mouse.button === Qt.RightButton && row.kind === "tag") {
                            tagMenu.tag = row.title
                            tagMenu.popup(row, mouse.x, mouse.y)
                        }
                    }
                }
            }
        }
    }

    Menu {
        id: feedMenu
        property var feedId: 0
        property string feedTitle: ""
        property bool nostr: false
        objectName: "feedMenu"
        implicitWidth: pane.menuWidth(feedMenu)
        Material.roundedScale: theme.radius
        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.08))
            border.color: Qt.alpha(theme.foreground, 0.15)
            border.width: 1
        }
        MenuItem { text: qsTr("Refresh"); enabled: !backend.refreshing; onTriggered: backend.refreshFeed(feedMenu.feedId) }
        // A hidden item still takes its place in a Menu unless its height goes too.
        MenuItem { text: qsTr("Open profile"); visible: feedMenu.nostr; height: visible ? implicitHeight : 0; onTriggered: backend.openProfile(feedMenu.feedId) }
        MenuItem { text: qsTr("Copy npub"); visible: feedMenu.nostr; height: visible ? implicitHeight : 0; onTriggered: backend.copyNpub(feedMenu.feedId) }
        MenuItem { objectName: "feedMenuMove"; text: qsTr("Move to category…"); onTriggered: pane.moveFeedRequested(feedMenu.feedId, feedMenu.feedTitle) }
        MenuItem { objectName: "feedMenuTags"; text: qsTr("Tags…"); onTriggered: pane.feedTagsRequested(feedMenu.feedId, feedMenu.feedTitle) }
        MenuItem { text: qsTr("Unsubscribe…"); onTriggered: pane.unsubscribeRequested(feedMenu.feedId, feedMenu.feedTitle) }
    }

    Menu {
        id: categoryMenu
        property string category: ""
        property string categoryTitle: ""
        objectName: "categoryMenu"
        implicitWidth: pane.menuWidth(categoryMenu)
        Material.roundedScale: theme.radius
        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.08))
            border.color: Qt.alpha(theme.foreground, 0.15)
            border.width: 1
        }
        MenuItem { objectName: "categoryMenuRename"; text: qsTr("Rename…"); onTriggered: pane.renameCategoryRequested(categoryMenu.category, categoryMenu.categoryTitle) }
        MenuItem { objectName: "categoryMenuDelete"; text: qsTr("Delete…"); onTriggered: pane.deleteCategoryRequested(categoryMenu.category, categoryMenu.categoryTitle) }
    }

    Menu {
        id: tagMenu
        property string tag: ""
        objectName: "tagMenu"
        implicitWidth: pane.menuWidth(tagMenu)
        Material.roundedScale: theme.radius
        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.08))
            border.color: Qt.alpha(theme.foreground, 0.15)
            border.width: 1
        }
        MenuItem { objectName: "tagMenuRename"; text: qsTr("Rename…"); onTriggered: pane.renameTagRequested(tagMenu.tag) }
        MenuItem { objectName: "tagMenuDelete"; text: qsTr("Delete…"); onTriggered: pane.deleteTagRequested(tagMenu.tag) }
    }

    Menu {
        id: viewMenu
        property string viewId: ""
        property string viewName: ""
        objectName: "viewMenu"
        implicitWidth: pane.menuWidth(viewMenu)
        Material.roundedScale: theme.radius
        background: Rectangle {
            radius: Math.min(4, theme.radius)
            color: Qt.tint(theme.background, Qt.alpha(theme.foreground, 0.08))
            border.color: Qt.alpha(theme.foreground, 0.15)
            border.width: 1
        }
        MenuItem { objectName: "viewMenuEdit"; text: qsTr("Edit…"); onTriggered: pane.editViewRequested(viewMenu.viewId) }
        MenuItem { objectName: "viewMenuUp"; text: qsTr("Move up"); onTriggered: backend.moveView(viewMenu.viewId, -1) }
        MenuItem { objectName: "viewMenuDown"; text: qsTr("Move down"); onTriggered: backend.moveView(viewMenu.viewId, 1) }
        MenuItem { objectName: "viewMenuDelete"; text: qsTr("Delete…"); onTriggered: pane.deleteViewRequested(viewMenu.viewId, viewMenu.viewName) }
    }
}
