import QtQuick
import Quickshell.Io
import qs.Commons
import qs.Ui

// Readstr's unread count in the Omarchy bar. It only runs `readstr count`,
// which opens the library read-only and fetches nothing, and never opens the
// database itself. The count is read every minute, and at once when the
// window's unread count changes and it calls the `readstr` IPC target.
//
// The bar has one of these per screen. Only the first of them runs the
// count and hands what it read to the others, so one `readstr count` runs
// however many screens there are.
BarWidget {
  id: root
  moduleName: "readstr"

  // -1 until a count has been read, or after one could not be.
  property int unread: -1
  // A recount asked for while a count is running, which may have read the
  // library before the change that asked for it.
  property bool recountPending: false

  // This widget on every screen, as the bar lists them; empty while the
  // bar has not listed this one yet.
  function peers() {
    return root.bar && typeof root.bar.moduleWidgets === "function"
      ? root.bar.moduleWidgets(root.moduleName) : []
  }

  // The widget that counts: the first the bar lists, or this one when the
  // bar lists none yet, so a widget never waits on a counter that is not
  // there. Recomputed each time, so another takes over when the first
  // one's screen goes away.
  function counter() {
    const items = root.peers()
    return items.length > 0 && items[0] && typeof items[0].count === "function" ? items[0] : root
  }

  // Runs the count here, or once this one is done.
  function count() {
    if (countProc.running) root.recountPending = true
    else countProc.running = true
  }

  // Every minute: the counter counts, and the others show what it last
  // read, which is also how a widget on a screen just plugged in gets the
  // count without running one of its own.
  function refresh() {
    const first = root.counter()
    if (first === root) root.count()
    else root.unread = first.unread
  }

  function showCount(value) {
    root.unread = value
  }

  // The command's output is untrusted text: only a whole, non-negative
  // number of unread articles is shown.
  function parseCount(text) {
    try {
      const value = JSON.parse(String(text || "")).unread
      return Number.isInteger(value) && value >= 0 ? value : -1
    } catch (e) {
      return -1
    }
  }

  function open() {
    if (root.bar) root.bar.run("omarchy-launch-or-focus '^readstr$' 'uwsm-app -- readstr'")
  }

  implicitWidth: button.implicitWidth
  implicitHeight: button.implicitHeight

  Translations { id: strings; directory: Qt.resolvedUrl("i18n") }

  ShellIpc {
    target: "readstr"

    function recount(): void {
      root.counter().count()
    }
  }

  Process {
    id: countProc
    command: ["readstr", "count", "--json"]
    stdout: StdioCollector {
      id: countOut
      waitForEnd: true
    }
    onExited: function(exitCode) {
      const value = exitCode === 0 ? root.parseCount(countOut.text) : -1
      root.unread = value
      const items = root.peers()
      for (let i = 0; i < items.length; i++) {
        if (items[i] && items[i] !== root && typeof items[i].showCount === "function") items[i].showCount(value)
      }
      if (root.recountPending) {
        root.recountPending = false
        root.count()
      }
    }
  }

  Timer {
    interval: 60000
    running: true
    repeat: true
    triggeredOnStart: true
    onTriggered: root.refresh()
  }

  BarIconButton {
    id: button
    anchors.fill: parent
    bar: root.bar
    text: "\uf09e"
    labelText: root.unread > 0 && !root.vertical ? I18n.formatNumber(root.unread) : ""
    slotSize: Style.bar.statusSlot
    tooltipText: root.unread >= 0
      ? strings.tn("bar.unread", root.unread).arg(I18n.formatNumber(root.unread))
      : "Readstr"
    onPressed: root.open()
  }
}
