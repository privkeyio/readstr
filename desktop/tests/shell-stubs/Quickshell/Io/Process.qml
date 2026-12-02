import QtQuick

// Stands in for Quickshell's Process, which would run the command: a test
// reads `command` and `starts`, and ends a run with finish().
QtObject {
  property var command: []
  property bool running: false
  property QtObject stdout: null
  property int starts: 0

  signal exited(int exitCode, int exitStatus)

  onRunningChanged: if (running) starts++

  function finish(code, text) {
    if (stdout) stdout.text = text
    running = false
    exited(code, 0)
  }
}
