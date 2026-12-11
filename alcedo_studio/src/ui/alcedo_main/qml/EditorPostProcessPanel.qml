import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import Alcedo.Main 1.0

// Post Processing page. Detail follows the selected Color Grade or Display Transform.
// Diffusion, Film Grain, and Halation always edit the Display Transform.
Item {
    id: root
    objectName: "editorAdjustmentPanel_post"

    property var theme: null
    property var editorSession: null
    property bool controlsEnabled: true
    property string selectedNodeId: ""
    property string selectedNodeKind: ""

    readonly property color colText: theme ? theme.colText : appTheme.textColor
    readonly property color colMuted: theme ? theme.colTextMuted : appTheme.textMutedColor
    readonly property color colCardSurface: theme ? theme.colCardSurface : appTheme.cardSurfaceColor
    readonly property color colCardBorder: theme ? theme.colCardBorder : appTheme.cardBorderColor
    readonly property color colHover: theme ? theme.colHover : appTheme.hoverColor
    readonly property color colAccent: theme ? theme.colAccentPrimary : appTheme.accentColor
    readonly property color colBase: theme ? theme.colBgBase : appTheme.bgBaseColor

    // The film print takes its halation from the film layers, and its grain in its negative with
    // the Film Grain slider and the Format selector of the Display Transform page. So with the
    // film print this page hides the Grain and Halation section. The stored values do not change, and the
    // section returns with another method.
    property bool filmPrintSelected: false

    EditorParameterCatalog {
        id: parameterCatalog
    }

    readonly property bool gradeDetail: selectedNodeKind === "colorGrade"
    readonly property bool detailEnabled: controlsEnabled && selectedNodeId !== ""
                                          && projectedDetailOwnerId === selectedNodeId
    property string projectedDetailOwnerId: ""
    readonly property string photoScope: editorSession
                                         ? String(editorSession.viewportIdentityKey || "") : ""

    readonly property list<Item> detailSliders: [textureSlider, claritySlider, dehazeSlider,
                                                sharpenSlider, sharpenRadiusSlider,
                                                sharpenThresholdSlider]
    property bool initialized: false

    function settleControls(exceptModel) {
        for (const slider of [diffusionSlider, filmGrainSlider, halationSlider, ...detailSliders]) {
            if (slider.model === exceptModel)
                continue
            slider.model.finishDrag()
            slider.model.commitImmediately()
        }
    }

    onSelectedNodeIdChanged: {
        if (!root.initialized)
            return
        for (const slider of detailSliders)
            slider.cancelTextEdit()
        settleControls(null)
        loadFromSnapshot(root.editorSession ? root.editorSession.adjustmentSnapshot : null)
    }

    onPhotoScopeChanged: {
        if (!root.initialized)
            return
        for (const slider of detailSliders) {
            slider.cancelTextEdit()
            slider.model.discardPendingInput()
        }
        loadFromSnapshot(root.editorSession ? root.editorSession.adjustmentSnapshot : null)
    }

    Component.onCompleted: {
        root.initialized = true
        filmFormatModel.currentIndex = filmFormatModel.defaultIndex
        // Bootstrap when the stack has not yet projected. Settled fan-out still
        // owns ongoing echoes via EditorAdjustmentStack.
        loadFromSnapshot(root.editorSession ? root.editorSession.adjustmentSnapshot : null)
    }

    function loadFromSnapshot(snapshot) {
        root.projectedDetailOwnerId = snapshot ? String(snapshot.detailOwnerId || "") : ""
        const detail = root.selectedNodeId !== ""
                       && root.projectedDetailOwnerId === root.selectedNodeId
        for (const slider of detailSliders) {
            const model = slider.model
            if (detail)
                model.loadFromSnapshot(snapshot)
            else if (!model.dragActive && !model.pendingSettled)
                model.value = model.defaultValue
        }
        if (snapshot === undefined || snapshot === null)
            return
        const odt = snapshot["odt"]
        const odtValue = odt !== undefined && odt !== null ? parameterCatalog.uiValue("odt", odt)
                                                           : null
        root.filmPrintSelected = odtValue !== null && odtValue.method === "film_print"
        root.loadFilmFormat(snapshot)
        // Each model converts its Model value to UI units through EditorParameterCatalog.
        diffusionModel.loadFromSnapshot(snapshot)
        filmGrainModel.loadFromSnapshot(snapshot)
        halationModel.loadFromSnapshot(snapshot)
    }

    EditorAdjustmentValueModel {
        id: diffusionModel
        enabled: root.controlsEnabled
        objectName: "postDiffusionModel"
        fieldKey: "diffusion"
        label: qsTr("Strength")
        submitter: root.editorSession
    }
    component DetailValueModel: EditorAdjustmentValueModel {
        enabled: root.detailEnabled
        lockTarget: true
        submitter: root.editorSession
    }

    DetailValueModel {
        id: textureModel
        objectName: "postTextureModel"
        fieldKey: "texture"
        label: qsTr("Texture")
    }
    DetailValueModel {
        id: clarityModel
        objectName: "postClarityModel"
        fieldKey: "clarity"
        label: qsTr("Clarity")
    }
    DetailValueModel {
        id: dehazeModel
        objectName: "postDehazeModel"
        fieldKey: "dehaze"
        label: qsTr("Dehaze")
    }
    DetailValueModel {
        id: sharpenModel
        objectName: "postSharpenModel"
        fieldKey: "sharpen"
        label: qsTr("Sharpen")
    }
    DetailValueModel {
        id: sharpenRadiusModel
        objectName: "postSharpenRadiusModel"
        fieldKey: "sharpen"
        component: "radius"
        label: qsTr("Sharpen Radius")
    }
    DetailValueModel {
        id: sharpenThresholdModel
        objectName: "postSharpenThresholdModel"
        fieldKey: "sharpen"
        component: "threshold"
        label: qsTr("Sharpen Threshold")
        suffix: "%"
    }

    component PostSlider: AdjustmentSlider {
        onEditStarting: function(activeModel) { root.settleControls(activeModel) }
    }

    component DetailSlider: PostSlider {
        onTextEditStarted: {
            root.settleControls(model)
            model.beginTextEdit()
        }
        onTextEditFinished: model.endTextEdit()
    }
    EditorAdjustmentValueModel {
        id: filmGrainModel
        enabled: root.controlsEnabled
        objectName: "postFilmGrainModel"
        fieldKey: "film_grain"
        label: qsTr("Film Grain")
        submitter: root.editorSession
    }
    // The film format of the DRT node: one write of film_format per selection.
    EditorAdjustmentEnumModel {
        id: filmFormatModel
        enabled: root.controlsEnabled
        objectName: "postFilmFormatModel"
        fieldKey: "film_format"
        label: qsTr("Format")
        entries: parameterCatalog.options("film_format", "film_format")
        defaultIndex: Math.max(0, root.indexOfFilmFormat(
                                   parameterCatalog.uiDefault("film_format").film_format))
        submitter: root.editorSession
        paramsBuilder: function(value) {
            return parameterCatalog.modelParamsJson("film_format", { film_format: value })
        }
    }

    /// Index of the format identifier @p value in the Format entries, or -1.
    function indexOfFilmFormat(value) {
        const entries = parameterCatalog.options("film_format", "film_format")
        for (var i = 0; i < entries.length; ++i) {
            if (String(entries[i].value) === String(value))
                return i
        }
        return -1
    }

    /// Load the film format of the snapshot into the Format model. Loading never submits.
    function loadFilmFormat(snapshot) {
        if (snapshot === undefined || snapshot === null)
            return
        const entry = snapshot["film_format"]
        if (entry === undefined || entry === null)
            return
        const index = root.indexOfFilmFormat(parameterCatalog.uiValue("film_format", entry).film_format)
        if (index >= 0 && index !== filmFormatModel.currentIndex)
            filmFormatModel.currentIndex = index
    }

    EditorAdjustmentValueModel {
        id: halationModel
        enabled: root.controlsEnabled
        objectName: "postHalationModel"
        fieldKey: "halation"
        label: qsTr("Halation")
        submitter: root.editorSession
    }

    component SectionShell: CollapsibleSection {
        Layout.fillWidth: true
        expanded: true
        controlsEnabled: root.controlsEnabled
        surfaceColor: root.colCardSurface
        disabledSurfaceColor: root.colCardSurface
        borderColor: root.colCardBorder
        textColor: root.colText
        mutedColor: root.colMuted
        hoverColor: root.colHover
        accentColor: root.colAccent
    }

    Flickable {
        id: postScroll
        objectName: "editorPostProcessPanelScroll"
        anchors.fill: parent
        contentWidth: width
        contentHeight: postColumn.implicitHeight
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.VerticalFlick
        pressDelay: 0

        property int inputLockCount: 0
        function beginInputLock() {
            if (inputLockCount === 0)
                interactive = false
            inputLockCount += 1
        }
        function endInputLock() {
            if (inputLockCount > 0)
                inputLockCount -= 1
            if (inputLockCount <= 0) {
                inputLockCount = 0
                interactive = true
            }
        }

        WheelHandler {
            acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
            grabPermissions: PointerHandler.CanTakeOverFromItems
                             | PointerHandler.CanTakeOverFromHandlersOfDifferentType
                             | PointerHandler.ApprovesTakeOverByAnything
            onWheel: function (event) {
                var step = event.pixelDelta.y !== 0
                           ? event.pixelDelta.y
                           : event.angleDelta.y / 120 * 48
                var maxY = Math.max(0, postScroll.contentHeight - postScroll.height)
                postScroll.contentY = Math.max(0, Math.min(maxY, postScroll.contentY - step))
                event.accepted = true
            }
        }

        ColumnLayout {
            id: postColumn
            width: postScroll.width
            spacing: appTheme.spaceSm

            Label {
                Layout.fillWidth: true
                text: qsTr("Post Processing")
                color: root.colText
                font.pixelSize: appTheme.fontSizeTitle
                font.weight: appTheme.fontWeightHeading
            }

            SectionShell {
                objectName: "editorAdjustmentGroupShell_post_diffusion"
                title: qsTr("Diffusion")
                bodyContentHeight: diffusionBody.implicitHeight + appTheme.spaceSm

                ColumnLayout {
                    id: diffusionBody
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: appTheme.spaceXs
                    spacing: appTheme.spaceSm
                    PostSlider {
                        id: diffusionSlider
                        objectName: "postDiffusionSlider"
                        Layout.fillWidth: true
                        model: diffusionModel
                        flickable: postScroll
                    }
                }
            }

            SectionShell {
                objectName: "editorAdjustmentGroupShell_post_detail"
                title: qsTr("Detail")
                bodyContentHeight: detailBody.implicitHeight + appTheme.spaceSm

                ColumnLayout {
                    id: detailBody
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: appTheme.spaceXs
                    spacing: appTheme.spaceSm
                    DetailSlider {
                        id: textureSlider
                        objectName: "postTextureSlider"
                        Layout.fillWidth: true
                        model: textureModel
                        flickable: postScroll
                    }
                    DetailSlider {
                        id: claritySlider
                        objectName: "postClaritySlider"
                        Layout.fillWidth: true
                        model: clarityModel
                        flickable: postScroll
                    }
                    DetailSlider {
                        id: dehazeSlider
                        objectName: "postDehazeSlider"
                        Layout.fillWidth: true
                        model: dehazeModel
                        flickable: postScroll
                    }
                    DetailSlider {
                        id: sharpenSlider
                        objectName: "postSharpenSlider"
                        Layout.fillWidth: true
                        model: sharpenModel
                        flickable: postScroll
                    }
                    DetailSlider {
                        id: sharpenRadiusSlider
                        objectName: "postSharpenRadiusSlider"
                        visible: root.gradeDetail
                        model: sharpenRadiusModel
                        flickable: postScroll
                    }
                    DetailSlider {
                        id: sharpenThresholdSlider
                        objectName: "postSharpenThresholdSlider"
                        visible: root.gradeDetail
                        model: sharpenThresholdModel
                        flickable: postScroll
                    }
                }
            }

            SectionShell {
                objectName: "editorAdjustmentGroupShell_post_texture"
                title: qsTr("Grain and Halation")
                visible: !root.filmPrintSelected
                bodyContentHeight: textureBody.implicitHeight + appTheme.spaceSm

                ColumnLayout {
                    id: textureBody
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.margins: appTheme.spaceXs
                    spacing: appTheme.spaceSm
                    PostSlider {
                        id: filmGrainSlider
                        objectName: "postFilmGrainSlider"
                        Layout.fillWidth: true
                        model: filmGrainModel
                        flickable: postScroll
                    }

                    Label {
                        Layout.fillWidth: true
                        Layout.topMargin: appTheme.spaceXs
                        text: qsTr("Format")
                        color: root.colMuted
                        font.pixelSize: appTheme.fontSizeCaption
                        font.weight: appTheme.fontWeightStrong
                    }

                    // One write of film_format per click. The Post Processing page and the
                    // Display Transform page write the same field, so both show its value.
                    SegmentedCardSwitcher {
                        objectName: "postFilmFormatControl"
                        Layout.fillWidth: true
                        entries: filmFormatModel.entries
                        currentIndex: filmFormatModel.currentIndex
                        currentValue: filmFormatModel.currentValue
                        enabled: root.controlsEnabled
                        trackColor: root.colBase
                        trackBorderColor: root.colCardBorder
                        textColor: root.colText
                        hoverColor: root.colHover
                        onSelected: function(index, value) {
                            root.settleControls(null)
                            filmFormatModel.selectIndex(index)
                        }
                    }

                    PostSlider {
                        id: halationSlider
                        objectName: "postHalationSlider"
                        Layout.fillWidth: true
                        model: halationModel
                        flickable: postScroll
                    }
                }
            }
        }
    }
}
