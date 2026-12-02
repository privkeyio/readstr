import QtQuick

Item {
  property QtObject bar: null
  property string text: ""
  property string labelText: ""
  property string tooltipText: ""
  property real slotSize: 0

  signal pressed(int button)

  implicitWidth: 24
  implicitHeight: 24
}
