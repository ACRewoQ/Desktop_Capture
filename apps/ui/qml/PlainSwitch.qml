import QtQuick

// On / off switch for a plain value (not an engine parameter), looks like ParamSwitch.
Item {
    id: root
    property bool checked: false
    signal toggled(bool checked)
    width: parent ? parent.width : 0
    height: Theme.touch

    Rectangle {
        objectName: "switch"
        anchors { right: parent.right; verticalCenter: parent.verticalCenter }
        width: 72
        height: 36
        radius: 18
        color: root.checked ? Theme.accentDim : Theme.control
        Rectangle {
            width: 28; height: 28; radius: 14
            y: 4
            x: root.checked ? parent.width - width - 4 : 4
            color: root.checked ? Theme.accent : "#c8ccd2"
            Behavior on x { NumberAnimation { duration: 120 } }
        }
    }
    TapHandler { onTapped: root.toggled(!root.checked) }
}
