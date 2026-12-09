import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Effects

// Delete-from-project / remove-from-album confirmation popup. The host
// builds the confirm text and calls openWith(); acceptance is signalled
// back so the host can run the delete and clear pending targets.
Popup {
    id: root
    property var theme: null
    property var host: null
    property Item blurSource: null
    property string confirmText: ""
    // Image deletes add the note about source files; a collection delete writes its own text.
    property bool appendSourceFilesNote: true
    // Image deletes stay disabled while a task locks the clicked image; the delete skips each
    // other locked image (#1135). Other hosts bind their own.
    property bool confirmEnabled: appModules.interactionPolicy.canDeleteFocused
    signal cancelled()
    signal confirmed()
    modal: true
    focus: true
    closePolicy: Popup.CloseOnEscape
    width: host ? Math.min(host.width - 36, 520) : 520
    height: deleteConfirmContent.implicitHeight + 36
    x: host ? Math.round((host.width - width) / 2) : 0
    y: host ? Math.round((host.height - height) / 2) : 0

    Overlay.modal: Item {
        anchors.fill: parent

        MultiEffect {
            anchors.fill: parent
            source: root.blurSource
            blurEnabled: true
            blur: 0.6
            blurMax: 64
            saturation: -0.2
        }

        Rectangle {
            anchors.fill: parent
            color: root.theme ? root.theme.colOverlay : Qt.rgba(0, 0, 0, 0.5)
        }

        MouseArea { anchors.fill: parent; hoverEnabled: true }
    }

    background: Rectangle {
        radius: 14
        color: appTheme.bgDeepColor
        border.width: 0
    }

    onClosed: {
        root.confirmText = ""
    }

    function openWith(text) {
        root.confirmText = text
        root.open()
    }

    contentItem: ColumnLayout {
        id: deleteConfirmContent
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 18
        spacing: 12

        Label {
            text: qsTr("Confirm Deletion")
            font.family: root.theme ? root.theme.headlineFontFamily : appTheme.headlineFontFamily
            font.pixelSize: 24
            font.weight: 700
            color: root.theme ? root.theme.colText : appTheme.textColor
        }

        Label {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: root.confirmText.length === 0
                  ? ""
                  : root.appendSourceFilesNote
                    ? qsTr("%1\nOriginal source files on disk will be kept.")
                          .arg(root.confirmText)
                    : root.confirmText
            color: root.theme ? root.theme.colText : appTheme.textColor
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10

            Item { Layout.fillWidth: true }

            DialogActionButton {
                id: deleteCancelButton
                text: qsTr("Cancel")
                onClicked: {
                    root.cancelled()
                    root.close()
                }
            }

            DialogActionButton {
                id: deleteConfirmButton
                text: qsTr("Delete")
                kind: "danger"
                enabled: root.confirmEnabled
                onClicked: {
                    root.close()
                    root.confirmed()
                }
            }
        }
    }
}