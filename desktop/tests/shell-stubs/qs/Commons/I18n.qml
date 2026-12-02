pragma Singleton
import QtQuick

// Brackets the number, so a test sees that it was formatted through here.
QtObject {
  function formatNumber(value, decimals) {
    return "[" + value + "]"
  }
}
