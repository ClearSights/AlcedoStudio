// Copyright 2026 Alcedo Studio contributors
// SPDX-License-Identifier: GPL-3.0-only
// Additional permission under GPLv3 section 7 applies; see the LICENSE file.

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Alcedo.Main 1.0

Popup {
    id: root
    objectName: "lightroomCatalogImportDialog"

    required property LightroomCatalogImportController controller
    property bool pendingPicker: false
    property bool detailsExpanded: false
    signal chooseCatalogRequested()
    signal collectionsRequested()

    readonly property int phase: controller.phase
    readonly property bool reviewing: phase === LightroomCatalogImportController.Review
    readonly property bool result: phase === LightroomCatalogImportController.Result
    readonly property bool readError: phase === LightroomCatalogImportController.ReadError
    readonly property bool writeError: phase === LightroomCatalogImportController.WriteError
    readonly property bool showCounts: reviewing || result
    readonly property var counts: showCounts ? controller.counts : ({})
    readonly property var omittedRows: showCounts ? controller.omissions : []
    readonly property Item detailsAction: detailList.headerItem
                                          ? detailList.headerItem.detailsAction : null
    readonly property var countRows: [
        [qsTr("Matched photos"), "matched"],
        [qsTr("Unmatched photos"), "unmatched"],
        [qsTr("Star ratings"), "ratings"],
        [qsTr("Picks"), "picks"],
        [qsTr("Delete marks"), "deleteMarks"],
        [qsTr("Existing ratings kept"), "retainedRatings"],
        [qsTr("Existing flags kept"), "retainedFlags"],
        [qsTr("Ambiguous paths"), "ambiguous"],
        [qsTr("Collections"), "collections"],
        [qsTr("Collection sets"), "collectionSets"],
        [qsTr("Collection links"), "links"],
        [qsTr("Folder stacks"), "folderStacks"],
        [qsTr("Collection stacks"), "collectionStacks"],
        [qsTr("Partial folder stacks"), "partialStacks"],
        [qsTr("Skipped stacks"), "skippedStacks"],
        [qsTr("Existing stacks reused"), "existingStacks"]
    ]

    modal: true
    focus: true
    closePolicy: controller.busy ? Popup.NoAutoClose : Popup.CloseOnEscape
    anchors.centerIn: parent
    width: parent ? Math.min(640, parent.width - appTheme.spaceLg * 2) : 640
    height: parent ? Math.min(implicitHeight, parent.height - appTheme.spaceLg * 2) : implicitHeight
    padding: appTheme.spaceLg
    function focusTitle() {
        if (opened)
            titleLabel.forceActiveFocus()
    }

    onOpened: Qt.callLater(focusTitle)
    onPhaseChanged: {
        if (phase !== LightroomCatalogImportController.Review
                && phase !== LightroomCatalogImportController.Result)
            detailsExpanded = false
        if (phase === LightroomCatalogImportController.Idle)
            close()
        else if (!controller.busy)
            Qt.callLater(focusTitle)
    }

    component BodyLabel: Label {
        Layout.fillWidth: true
        color: appTheme.textColor
        font.family: appTheme.uiFontFamily
        font.pixelSize: appTheme.fontSizeBody
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }

    Overlay.modal: Rectangle { color: appTheme.overlayColor }

    background: Rectangle {
        radius: appTheme.panelRadius
        color: appTheme.bgDeepColor
        border.width: 1
        border.color: appTheme.dividerColor
    }

    contentItem: ColumnLayout {
        spacing: appTheme.spaceSm

        BodyLabel {
            id: titleLabel
            objectName: "lightroomImportTitle"
            text: {
                if (root.phase === LightroomCatalogImportController.Reading)
                    return qsTr("Reading Lightroom catalog…")
                if (root.phase === LightroomCatalogImportController.Writing)
                    return qsTr("Importing Lightroom catalog…")
                if (root.result)
                    return qsTr("Lightroom import complete")
                if (root.readError)
                    return qsTr("Could not read the Lightroom catalog")
                if (root.writeError)
                    return qsTr("Lightroom import failed")
                return qsTr("Review Lightroom import")
            }
            font.family: appTheme.headlineFontFamily
            font.pixelSize: appTheme.fontSizeHeadline
            font.weight: appTheme.fontWeightStrong
            Accessible.role: Accessible.Heading
            focusPolicy: Qt.TabFocus
            KeyNavigation.priority: KeyNavigation.BeforeItem
            KeyNavigation.tab: root.detailsAction && root.detailsAction.visible
                               ? root.detailsAction : dismissButton
            KeyNavigation.backtab: primaryButton.visible && primaryButton.enabled
                                   ? primaryButton : dismissButton
        }

        BodyLabel {
            color: appTheme.textMutedColor
            text: qsTr("Catalog: %1").arg(root.controller.catalogName)
        }
        BodyLabel {
            color: appTheme.textMutedColor
            text: qsTr("Project: %1").arg(root.controller.projectName)
        }

        ListView {
            id: detailList
            objectName: "lightroomImportDetails"
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: (headerItem ? headerItem.implicitHeight : 0)
                                    + (root.detailsExpanded ? root.width / 4 : 0)
            clip: true
            spacing: appTheme.spaceSm
            boundsBehavior: Flickable.StopAtBounds
            activeFocusOnTab: root.detailsExpanded
            keyNavigationEnabled: root.detailsExpanded
            KeyNavigation.priority: KeyNavigation.BeforeItem
            KeyNavigation.tab: dismissButton
            KeyNavigation.backtab: root.detailsAction
            ScrollBar.vertical: ScrollBar { policy: ScrollBar.AsNeeded }
            model: root.detailsExpanded ? root.omittedRows : []

            header: ColumnLayout {
                property alias detailsAction: detailsButton
                width: detailList.width - appTheme.spaceMd
                spacing: appTheme.spaceSm

                BusyIndicator {
                    Layout.alignment: Qt.AlignHCenter
                    visible: root.controller.busy
                    running: visible
                }
                BodyLabel {
                    visible: root.reviewing
                    text: qsTr("A first import can fill unrated and unflagged photos, including values previously cleared in Alcedo.")
                }
                BodyLabel {
                    visible: root.reviewing && root.controller.reviewChanged
                    text: qsTr("The project changed. Review the updated counts before importing.")
                }
                BodyLabel {
                    visible: root.reviewing && !root.controller.hasChanges
                    text: qsTr("There are no changes to import.")
                }
                BodyLabel {
                    visible: root.result && root.controller.hasCommitted
                    text: qsTr("Use Save Project to keep these changes in the project file.")
                }
                BodyLabel {
                    visible: root.result && !root.controller.hasCommitted
                    text: qsTr("There are no changes to import.")
                }
                BodyLabel {
                    visible: root.writeError
                    text: qsTr("The import was rolled back. You can review the catalog again.")
                }
                BodyLabel {
                    visible: root.readError || root.writeError
                    color: appTheme.dangerColor
                    text: root.controller.error
                }

                GridLayout {
                    Layout.fillWidth: true
                    visible: root.showCounts
                    columns: width >= 480 ? 2 : 1
                    uniformCellWidths: true
                    columnSpacing: appTheme.spaceMd
                    rowSpacing: appTheme.spaceSm
                    Repeater {
                        model: root.countRows
                        delegate: RowLayout {
                            id: countRow
                            required property var modelData
                            Layout.fillWidth: true
                            spacing: appTheme.spaceSm
                            BodyLabel { text: countRow.modelData[0] }
                            BodyLabel {
                                Layout.fillWidth: false
                                text: Number(root.counts[countRow.modelData[1]] || 0)
                                      .toLocaleString(Qt.locale(), "f", 0)
                            }
                        }
                    }
                }
                DialogActionButton {
                    id: detailsButton
                    objectName: "lightroomImportToggleDetails"
                    visible: root.omittedRows.length > 0
                    Layout.fillWidth: true
                    Layout.topMargin: appTheme.spaceSm
                    Layout.bottomMargin: appTheme.spaceSm
                    buttonRadius: appTheme.controlRadiusSmall
                    text: root.detailsExpanded ? qsTr("Hide details")
                                               : qsTr("Show details (%1)").arg(root.omittedRows.length)
                    KeyNavigation.priority: KeyNavigation.BeforeItem
                    KeyNavigation.tab: root.detailsExpanded ? detailList : dismissButton
                    KeyNavigation.backtab: titleLabel
                    onClicked: root.detailsExpanded = !root.detailsExpanded
                }
            }
            delegate: BodyLabel {
                required property var modelData
                width: detailList.width - appTheme.spaceMd
                text: modelData.member.length > 0
                      ? qsTr("%1 %2, photo %3: %4")
                            .arg(modelData.kind).arg(modelData.record).arg(modelData.member)
                            .arg(modelData.reason)
                      : qsTr("%1 %2: %3").arg(modelData.kind).arg(modelData.record).arg(modelData.reason)
            }
        }

        RowLayout {
            Layout.fillWidth: true
            visible: !root.controller.busy
            spacing: appTheme.spaceSm
            Item { Layout.fillWidth: true }
            DialogActionButton {
                id: dismissButton
                objectName: "lightroomImportDismiss"
                Layout.fillWidth: true
                buttonRadius: appTheme.controlRadiusSmall
                text: root.reviewing ? qsTr("Cancel") : qsTr("Close")
                KeyNavigation.priority: KeyNavigation.BeforeItem
                KeyNavigation.tab: primaryButton.visible && primaryButton.enabled
                                   ? primaryButton : titleLabel
                KeyNavigation.backtab: root.detailsExpanded ? detailList
                                       : root.detailsAction && root.detailsAction.visible
                                         ? root.detailsAction : titleLabel
                onClicked: root.close()
            }
            DialogActionButton {
                id: primaryButton
                objectName: "lightroomImportPrimary"
                Layout.fillWidth: true
                buttonRadius: appTheme.controlRadiusSmall
                kind: "light"
                visible: root.reviewing || root.readError || root.writeError
                         || root.controller.hasNewCollections
                enabled: (!root.reviewing || root.controller.canApply)
                         && (!root.result || root.controller.canShowCollections)
                text: root.readError ? qsTr("Choose Catalog")
                      : root.writeError ? qsTr("Review Again")
                      : root.result ? qsTr("Show Collections") : qsTr("Import")
                KeyNavigation.priority: KeyNavigation.BeforeItem
                KeyNavigation.tab: titleLabel
                KeyNavigation.backtab: dismissButton
                onClicked: {
                    if (root.readError)
                        root.chooseCatalogRequested()
                    else if (root.writeError)
                        root.controller.RetryReview()
                    else if (root.result) {
                        if (root.controller.ShowCollections()) {
                            root.collectionsRequested()
                            root.close()
                        }
                    } else
                        root.controller.Apply()
                }
            }
        }
    }
}
