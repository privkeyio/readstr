pragma Singleton
import QtQuick

QtObject {
  readonly property QtObject bar: QtObject {
    readonly property real statusSlot: 24
  }
}
