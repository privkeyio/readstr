import QtQuick

// Gives back the key and the count's category, so a test sees which string
// was asked for; the catalogs themselves are checked on their own.
QtObject {
  property var directory: ""

  function t(key, fallback) {
    return key
  }

  function tn(key, count, fallback) {
    return key + (count === 1 ? " one " : " other ") + "%1"
  }
}
