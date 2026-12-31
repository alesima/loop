import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 760
    height: 820
    minimumWidth: 620
    minimumHeight: 600
    visible: true
    title: "Loop"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    readonly property var fadeOptions: [0, 0.5, 1, 2]
    // The preview and its empty state share one slot in the layout, so the
    // window does not jump when a render lands.
    readonly property int previewHeight: Math.min(200, Math.max(120, Math.round(height / 4)))
    property int selectedIndex: -1

    function paddedNumbers(count) {
        let numbers = [];
        for (let i = 0; i < count; ++i)
            numbers.push(i < 10 ? "0" + i : "" + i);
        return numbers;
    }
    function fadeOptionIndex(seconds) {
        let best = 0;
        let bestDelta = Number.MAX_VALUE;
        for (let i = 0; i < fadeOptions.length; ++i) {
            const delta = Math.abs(fadeOptions[i] - seconds);
            if (delta < bestDelta) {
                best = i;
                bestDelta = delta;
            }
        }
        return best;
    }
    function profileIndexForId(profileId) {
        for (let i = 0; i < backend.profiles.length; ++i) {
            if (backend.profiles[i].id === profileId)
                return i;
        }
        return 0;
    }
    function slideLayoutIndex(layout) {
        return layout === "lower-third" ? 1 : 0;
    }
    function slideLayoutAt(index) {
        return index === 1 ? "lower-third" : "center";
    }
    // A typed color becomes a swatch only once it is a whole hex color;
    // half-typed values stay transparent instead of warning on the binding.
    function hexColorOrTransparent(text) {
        return /^#([0-9a-fA-F]{6}|[0-9a-fA-F]{3})$/.test(text.trim()) ? text.trim() : "transparent";
    }
    // Single-key shortcuts give way while a dialog with a text field is
    // open, or typing in its fields would fire them.
    readonly property bool typing: slideDialog.opened || profileDialog.opened || clockDialog.opened || urlDialog.opened

    onActiveChanged: backend.setMonitoring(active)

    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }
    Shortcut {
        sequence: "Space"
        enabled: !win.typing
        onActivated: (backend.signageActive || backend.waitingForSchedule) ? backend.stopSignage() : backend.startSignage()
    }
    Shortcut { sequence: "Ctrl+O"; onActivated: backend.addMedia() }
    Shortcut { sequence: "Ctrl+U"; enabled: !win.typing; onActivated: urlDialog.open() }
    Shortcut {
        sequence: "Ctrl+T"
        enabled: !win.typing
        onActivated: {
            slideDialog.editingIndex = -1;
            slideDialog.open();
        }
    }
    Shortcut {
        sequence: "Ctrl+Shift+T"
        enabled: !win.typing
        onActivated: {
            clockDialog.editingIndex = -1;
            clockDialog.open();
        }
    }
    Shortcut { sequence: "Ctrl+R"; onActivated: backend.scan() }
    Shortcut {
        sequence: "Delete"
        enabled: !win.typing && win.selectedIndex >= 0 && win.selectedIndex < backend.items.length
        onActivated: {
            backend.removeItem(win.selectedIndex);
            if (win.selectedIndex >= backend.items.length)
                win.selectedIndex = backend.items.length - 1;
        }
    }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 24
            spacing: 14

            Label {
                text: qsTr("Digital signage")
                font.pixelSize: 28
                font.bold: true
            }

            Label {
                objectName: "status"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: backend.statusText
                color: theme.colors.muted || theme.foreground
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: implicitWidth
                    text: qsTr("Playlist profile")
                    font.bold: true
                }
                ComboBox {
                    objectName: "profileCombo"
                    model: backend.profileNames
                    currentIndex: backend.currentProfileIndex
                    enabled: !backend.rendering && !backend.signageActive
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setCurrentProfileIndex(index)
                }
                Button {
                    objectName: "newProfileButton"
                    text: qsTr("New profile")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: !backend.rendering && !backend.signageActive
                    onClicked: {
                        profileDialog.editing = false;
                        profileDialog.open();
                    }
                }
                Button {
                    objectName: "renameProfileButton"
                    text: qsTr("Rename profile")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: {
                        profileDialog.editing = true;
                        profileDialog.open();
                    }
                }
                Button {
                    objectName: "deleteProfileButton"
                    text: qsTr("Delete profile")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.profiles.length > 1 && !backend.rendering && !backend.signageActive
                    onClicked: deleteProfileDialog.open()
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: 110
                    text: qsTr("Resolution")
                    font.bold: true
                }
                ComboBox {
                    objectName: "resolutionCombo"
                    model: [qsTr("720p"), qsTr("1080p")]
                    currentIndex: backend.resolutionHeight >= 1080 ? 1 : 0
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setResolutionHeight(index === 1 ? 1080 : 720)
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: 110
                    text: qsTr("Transition")
                    font.bold: true
                }
                ComboBox {
                    objectName: "fadeCombo"
                    model: [qsTr("Off"), qsTr("%1s").arg(0.5), qsTr("%1s").arg(1), qsTr("%1s").arg(2)]
                    currentIndex: win.fadeOptionIndex(backend.fadeSeconds)
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.fadeSeconds = win.fadeOptions[index]
                }
                CheckBox {
                    objectName: "kenBurnsCheck"
                    text: qsTr("Ken Burns")
                    checked: backend.kenBurns
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onToggled: backend.kenBurns = checked
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: 110
                    text: qsTr("Layout")
                    font.bold: true
                }
                ComboBox {
                    objectName: "splitLayoutCombo"
                    model: [qsTr("Full"), qsTr("Split")]
                    currentIndex: backend.splitLayout ? 1 : 0
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.splitLayout = index === 1
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    // Sized to the text, not fixed: "Overvågningsmappe" in
                    // Danish is wider than the Resolution column.
                    Layout.preferredWidth: implicitWidth
                    text: qsTr("Watch folder")
                    font.bold: true
                }
                Button {
                    objectName: "watchFolderButton"
                    text: qsTr("Choose folder")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.chooseWatchFolder()
                }
                CheckBox {
                    objectName: "watchFolderCheck"
                    checked: backend.watchFolderEnabled
                    enabled: backend.watchFolder !== ""
                    focusPolicy: Qt.NoFocus
                    onToggled: backend.setWatchFolderEnabled(checked)
                }
                Label {
                    Layout.fillWidth: true
                    visible: backend.watchStatusText !== ""
                    text: backend.watchStatusText
                    color: backend.watchFolderProblem ? (theme.colors.red || theme.foreground)
                                                      : (theme.colors.muted || theme.foreground)
                    elide: Text.ElideRight
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: implicitWidth
                    text: qsTr("Schedule")
                    font.bold: true
                }
                CheckBox {
                    objectName: "scheduleCheck"
                    checked: backend.scheduleEnabled
                    focusPolicy: Qt.NoFocus
                    onToggled: backend.scheduleEnabled = checked
                }
                Label {
                    text: qsTr("From")
                    color: theme.colors.muted || theme.foreground
                }
                ComboBox {
                    objectName: "scheduleStartHourCombo"
                    Layout.preferredWidth: 84
                    model: win.paddedNumbers(24)
                    currentIndex: backend.scheduleStartHour
                    enabled: backend.scheduleEnabled
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setScheduleStartHour(index)
                }
                Label {
                    text: ":"
                    color: theme.colors.muted || theme.foreground
                }
                ComboBox {
                    objectName: "scheduleStartMinuteCombo"
                    Layout.preferredWidth: 84
                    model: win.paddedNumbers(60)
                    currentIndex: backend.scheduleStartMinute
                    enabled: backend.scheduleEnabled
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setScheduleStartMinute(index)
                }
                Label {
                    text: qsTr("to")
                    color: theme.colors.muted || theme.foreground
                }
                ComboBox {
                    objectName: "scheduleEndHourCombo"
                    Layout.preferredWidth: 84
                    model: win.paddedNumbers(24)
                    currentIndex: backend.scheduleEndHour
                    enabled: backend.scheduleEnabled
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setScheduleEndHour(index)
                }
                Label {
                    text: ":"
                    color: theme.colors.muted || theme.foreground
                }
                ComboBox {
                    objectName: "scheduleEndMinuteCombo"
                    Layout.preferredWidth: 84
                    model: win.paddedNumbers(60)
                    currentIndex: backend.scheduleEndMinute
                    enabled: backend.scheduleEnabled
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onActivated: index => backend.setScheduleEndMinute(index)
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                enabled: backend.scheduleEnabled

                Label {
                    Layout.preferredWidth: implicitWidth
                    text: qsTr("Days")
                    font.bold: true
                }
                Repeater {
                    model: [
                        { day: 0, label: qsTr("Mon") },
                        { day: 1, label: qsTr("Tue") },
                        { day: 2, label: qsTr("Wed") },
                        { day: 3, label: qsTr("Thu") },
                        { day: 4, label: qsTr("Fri") },
                        { day: 5, label: qsTr("Sat") },
                        { day: 6, label: qsTr("Sun") }
                    ]
                    delegate: CheckBox {
                        required property var modelData
                        text: modelData.label
                        checked: backend.scheduleDays[modelData.day]
                        focusPolicy: Qt.NoFocus
                        onToggled: backend.setScheduleDay(modelData.day, checked)
                    }
                }
                Item { Layout.fillWidth: true }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: implicitWidth
                    text: qsTr("Background track")
                    font.bold: true
                }
                Button {
                    objectName: "backgroundTrackButton"
                    text: qsTr("Choose track")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.chooseBackgroundTrack()
                }
                Label {
                    objectName: "backgroundTrackLabel"
                    Layout.fillWidth: true
                    text: backend.backgroundTrack !== "" ? backend.backgroundTrack : qsTr("No track")
                    color: theme.colors.muted || theme.foreground
                    elide: Text.ElideRight
                }
                Button {
                    objectName: "clearBackgroundTrackButton"
                    text: qsTr("Remove")
                    visible: backend.backgroundTrack !== ""
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.setBackgroundTrack("")
                }
            }

            ListView {
                id: playlistView
                objectName: "playlistView"
                visible: backend.items.length > 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                Layout.minimumHeight: 96
                clip: true
                model: backend.items
                spacing: 2
                delegate: Rectangle {
                    required property int index
                    required property var modelData
                    width: ListView.view.width
                    height: 52
                    radius: Math.min(4, theme.radius)
                    color: ListView.isCurrentItem ? theme.colors.selection : "transparent"

                    MouseArea {
                        anchors.fill: parent
                        onClicked: {
                            playlistView.currentIndex = index;
                            win.selectedIndex = index;
                        }
                    }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 10
                        anchors.rightMargin: 6
                        spacing: 10

                        Label {
                            Layout.preferredWidth: 52
                            text: modelData.kind === "image" ? qsTr("Image") : modelData.kind === "video" ? qsTr("Video") : modelData.kind === "clock" ? qsTr("Clock") : qsTr("Text")
                            color: theme.colors.muted || theme.foreground
                            font.pixelSize: 12
                        }
                        Label {
                            Layout.fillWidth: true
                            text: modelData.title
                            elide: Text.ElideRight
                        }
                        Label {
                            visible: modelData.missing
                            text: qsTr("Missing")
                            color: theme.colors.red || theme.foreground
                        }
                        Label {
                            text: modelData.duration > 0 ? qsTr("%1s").arg(modelData.duration) : qsTr("Full length")
                            color: theme.colors.muted || theme.foreground
                        }
                        CheckBox {
                            objectName: "itemSideCheck"
                            visible: modelData.kind === "text" || modelData.kind === "clock"
                            text: qsTr("Side")
                            checked: modelData.zone === "side"
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onToggled: backend.setItemSide(index, checked)
                        }
                        CheckBox {
                            objectName: "itemKenBurnsCheck"
                            visible: modelData.kind === "image"
                            text: qsTr("Ken Burns")
                            checked: modelData.kenBurns
                            opacity: backend.kenBurns ? 1 : 0.45
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onToggled: backend.setItemKenBurns(index, checked)
                        }
                        Button {
                            objectName: "itemKenBurnsDirectionButton"
                            visible: modelData.kind === "image" && modelData.kenBurns
                            text: modelData.kenBurnsDirection === "out" ? qsTr("Zoom out") : modelData.kenBurnsDirection === "left" ? qsTr("Pan left") : modelData.kenBurnsDirection === "right" ? qsTr("Pan right") : qsTr("Zoom in")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.cycleItemKenBurnsDirection(index)
                        }
                        // A drawn slide shows its own colors in the list, so
                        // a playlist's identity reads before it renders.
                        Rectangle {
                            visible: modelData.kind === "text" || modelData.kind === "clock"
                            Layout.preferredWidth: 26
                            Layout.preferredHeight: 26
                            radius: Math.min(4, theme.radius)
                            color: modelData.slideBackground
                            border.color: theme.colors.selection
                            Label {
                                anchors.centerIn: parent
                                text: "A"
                                color: modelData.slideTextColor
                                font.pixelSize: 13
                                font.bold: true
                            }
                        }
                        Button {
                            objectName: "editItemButton"
                            visible: modelData.kind === "text" || modelData.kind === "clock"
                            text: qsTr("Edit")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: {
                                if (modelData.kind === "clock") {
                                    clockDialog.editingIndex = index;
                                    clockDialog.open();
                                } else {
                                    slideDialog.editingIndex = index;
                                    slideDialog.open();
                                }
                            }
                        }
                        Button {
                            text: qsTr("Up")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.moveItem(index, -1)
                        }
                        Button {
                            text: qsTr("Down")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.moveItem(index, 1)
                        }
                        Button {
                            text: qsTr("Remove")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            onClicked: backend.removeItem(index)
                        }
                    }
                }
            }

            Label {
                visible: backend.items.length === 0
                Layout.fillWidth: true
                Layout.fillHeight: true
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
                wrapMode: Text.Wrap
                text: qsTr("Add photos, videos, a text slide, or a clock to begin")
                color: theme.colors.muted || theme.foreground
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Button {
                    objectName: "addMediaButton"
                    text: qsTr("Add media")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.addMedia()
                }
                Button {
                    objectName: "addUrlButton"
                    text: qsTr("Add URL")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: urlDialog.open()
                }
                Button {
                    objectName: "addTextButton"
                    text: qsTr("Add text slide")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: {
                        slideDialog.editingIndex = -1;
                        slideDialog.open();
                    }
                }
                Button {
                    objectName: "addClockButton"
                    text: qsTr("Add clock slide")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: {
                        clockDialog.editingIndex = -1;
                        clockDialog.open();
                    }
                }
                Button {
                    objectName: "renderButton"
                    text: qsTr("Render loop")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.items.length > 0 && !backend.rendering && !backend.signageActive
                    onClicked: backend.render()
                }
                ProgressBar {
                    Layout.fillWidth: true
                    visible: backend.rendering
                    value: backend.renderProgress
                }
            }

            Rectangle {
                objectName: "previewEmpty"
                visible: !backend.previewAvailable
                Layout.fillWidth: true
                Layout.preferredHeight: win.previewHeight
                Layout.minimumHeight: 0
                radius: theme.radius
                color: "transparent"
                border.color: theme.colors.selection

                Label {
                    anchors.fill: parent
                    anchors.margins: 16
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    wrapMode: Text.Wrap
                    text: backend.rendering ? qsTr("Rendering the loop…")
                                            : qsTr("No preview yet. Add media, press Render loop, and the preview will appear here.")
                    color: theme.colors.muted || theme.foreground
                }
            }

            Loader {
                objectName: "previewLoader"
                visible: backend.previewAvailable
                active: backend.previewAvailable
                source: backend.previewAvailable ? "Preview.qml" : ""
                Layout.fillWidth: true
                Layout.preferredHeight: win.previewHeight
                Layout.minimumHeight: 0
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    text: qsTr("TVs")
                    font.bold: true
                }
                Label {
                    Layout.fillWidth: true
                    visible: backend.tvs.length === 0
                    text: qsTr("No TVs found yet. Press Scan.")
                    color: theme.colors.muted || theme.foreground
                    elide: Text.ElideRight
                }
                Button {
                    objectName: "scanButton"
                    text: qsTr("Scan")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: !backend.scanning
                    onClicked: backend.scan()
                }
            }

            ListView {
                objectName: "tvView"
                visible: backend.tvs.length > 0
                Layout.fillWidth: true
                Layout.preferredHeight: 96
                clip: true
                model: backend.tvs
                spacing: 2
                delegate: RowLayout {
                    required property int index
                    required property var modelData
                    width: ListView.view.width
                    spacing: 10

                    CheckBox {
                        checked: modelData.chosen
                        focusPolicy: Qt.NoFocus
                        onToggled: backend.setTvChosen(index, checked)
                    }
                    Label {
                        Layout.fillWidth: true
                        text: modelData.model !== "" ? modelData.name + " (" + modelData.model + ")" : modelData.name
                        elide: Text.ElideRight
                    }
                    Label {
                        text: qsTr("Volume")
                        color: theme.colors.muted || theme.foreground
                    }
                    Slider {
                        objectName: "tvVolumeSlider"
                        Layout.preferredWidth: 110
                        from: 0
                        to: 100
                        // -1 is "this TV has not told us yet": park the
                        // slider in the middle, disabled, until it does.
                        value: modelData.volume >= 0 ? modelData.volume : 50
                        enabled: modelData.volume >= 0
                        focusPolicy: Qt.NoFocus
                        onMoved: backend.setTvVolume(index, Math.round(value))
                    }
                    CheckBox {
                        objectName: "tvMuteCheck"
                        text: qsTr("Mute")
                        checked: modelData.muted
                        enabled: modelData.volume >= 0
                        Material.roundedScale: theme.radius
                        focusPolicy: Qt.NoFocus
                        onToggled: backend.setTvMuted(index, checked)
                    }
                    ComboBox {
                        objectName: "tvProfileCombo"
                        Layout.preferredWidth: 150
                        model: backend.profileNames
                        currentIndex: win.profileIndexForId(modelData.profileId)
                        enabled: !backend.signageActive && !backend.rendering
                        Material.roundedScale: theme.radius
                        focusPolicy: Qt.NoFocus
                        onActivated: idx => {
                            if (idx >= 0 && idx < backend.profiles.length)
                                backend.setTvProfile(index, backend.profiles[idx].id);
                        }
                    }
                }
            }

            Label {
                Layout.fillWidth: true
                visible: backend.serverUrl !== ""
                text: qsTr("Serving %1").arg(backend.serverUrl)
                color: theme.colors.muted || theme.foreground
                elide: Text.ElideRight
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Button {
                    id: startButton
                    objectName: "startButton"
                    text: qsTr("Start signage")
                    highlighted: true
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.chosenCount > 0 && !backend.signageActive && !backend.waitingForSchedule && !backend.rendering
                    onClicked: backend.startSignage()
                    contentItem: Label {
                        text: startButton.text
                        font: startButton.font
                        color: startButton.enabled ? theme.accentForeground : (theme.colors.muted || theme.foreground)
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
                Button {
                    objectName: "stopButton"
                    text: qsTr("Stop signage")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.signageActive || backend.signageWanted
                    onClicked: backend.stopSignage()
                }
                Item { Layout.fillWidth: true }
            }
        }
    }

    Dialog {
        id: profileDialog
        objectName: "profileDialog"
        property bool editing: false
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        title: editing ? qsTr("Rename profile") : qsTr("New profile")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            profileNameField.text = editing ? backend.currentProfileName : "";
            profileNameField.forceActiveFocus();
        }
        onAccepted: {
            if (editing) {
                backend.renameProfile(backend.currentProfileId, profileNameField.text);
            } else {
                const profileId = backend.addProfile(profileNameField.text);
                if (profileId !== "")
                    backend.setCurrentProfile(profileId);
            }
        }

        ColumnLayout {
            implicitWidth: 420
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft

            TextField {
                id: profileNameField
                objectName: "profileNameField"
                Layout.fillWidth: true
                placeholderText: qsTr("Profile name")
                Material.roundedScale: theme.radius
            }
        }
    }

    Dialog {
        id: deleteProfileDialog
        objectName: "deleteProfileDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        title: qsTr("Delete profile")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAccepted: backend.removeProfile(backend.currentProfileId)

        ColumnLayout {
            implicitWidth: 420
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Delete this profile? Its rendered loop is removed and its TVs move to another profile.")
            }
        }
    }

    Dialog {
        id: slideDialog
        objectName: "slideDialog"
        // -1 adds a slide, an item index edits that slide in place.
        property int editingIndex: -1
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        title: qsTr("Text slide")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            const editing = editingIndex >= 0 && editingIndex < backend.items.length ? backend.items[editingIndex] : null;
            slideTitleField.text = editing ? editing.rawTitle : "";
            slideBodyField.text = editing ? editing.rawText : "";
            slideDurationSpin.value = editing ? editing.duration : 8;
            // A new slide starts from the last style used in this profile.
            slideBackgroundField.text = editing ? editing.slideBackground : backend.lastSlideBackground;
            slideTextColorField.text = editing ? editing.slideTextColor : backend.lastSlideTextColor;
            slideScaleSpin.value = editing ? editing.slideScale : backend.lastSlideScale;
            slideLayoutCombo.currentIndex = win.slideLayoutIndex(editing ? editing.slideLayout : backend.lastSlideLayout);
            slideTitleField.forceActiveFocus();
        }
        onAccepted: {
            const background = slideBackgroundField.text;
            const textColor = slideTextColorField.text;
            const scale = slideScaleSpin.value;
            const layout = win.slideLayoutAt(slideLayoutCombo.currentIndex);
            if (editingIndex >= 0) {
                backend.setTextSlide(editingIndex, slideTitleField.text, slideBodyField.text,
                                      slideDurationSpin.value, background, textColor, scale, layout);
            } else {
                backend.addTextSlide(slideTitleField.text, slideBodyField.text, slideDurationSpin.value,
                                      background, textColor, scale, layout);
            }
            editingIndex = -1;
        }

        ColumnLayout {
            implicitWidth: 420
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            TextField {
                id: slideTitleField
                objectName: "slideTitleField"
                Layout.fillWidth: true
                placeholderText: qsTr("Title")
                Material.roundedScale: theme.radius
            }
            TextArea {
                id: slideBodyField
                objectName: "slideBodyField"
                Layout.fillWidth: true
                Layout.preferredHeight: 76
                placeholderText: qsTr("Message")
                Material.roundedScale: theme.radius
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Duration") }
                SpinBox {
                    id: slideDurationSpin
                    objectName: "slideDurationSpin"
                    from: 2
                    to: 600
                    value: 8
                    Material.roundedScale: theme.radius
                }
                Label { text: qsTr("seconds") }
                Item { Layout.fillWidth: true }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Background") }
                TextField {
                    id: slideBackgroundField
                    objectName: "slideBackgroundField"
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                }
                Rectangle {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: Math.min(4, theme.radius)
                    color: win.hexColorOrTransparent(slideBackgroundField.text)
                    border.color: theme.colors.selection
                    Label {
                        anchors.centerIn: parent
                        text: "A"
                        color: win.hexColorOrTransparent(slideTextColorField.text) === "transparent" ? "white" : slideTextColorField.text
                        font.bold: true
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Text color") }
                TextField {
                    id: slideTextColorField
                    objectName: "slideTextColorField"
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                }
                Rectangle {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: Math.min(4, theme.radius)
                    color: win.hexColorOrTransparent(slideTextColorField.text)
                    border.color: theme.colors.selection
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Text size") }
                SpinBox {
                    id: slideScaleSpin
                    objectName: "slideScaleSpin"
                    from: 50
                    to: 200
                    stepSize: 5
                    value: 100
                    Material.roundedScale: theme.radius
                }
                Label { text: "%" }
                Item { Layout.fillWidth: true }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Layout") }
                ComboBox {
                    id: slideLayoutCombo
                    objectName: "slideLayoutCombo"
                    Layout.preferredWidth: 190
                    model: [qsTr("Centered"), qsTr("Lower third")]
                    currentIndex: 0
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                }
                Item { Layout.fillWidth: true }
            }
        }
    }

    Dialog {
        id: urlDialog
        objectName: "urlDialog"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        title: qsTr("Add media by URL")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            urlField.text = "";
            urlField.forceActiveFocus();
        }
        onAccepted: backend.addMediaUrl(urlField.text)

        ColumnLayout {
            implicitWidth: 420
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            TextField {
                id: urlField
                objectName: "urlField"
                Layout.fillWidth: true
                placeholderText: qsTr("Media URL")
                Material.roundedScale: theme.radius
            }
        }
    }

    Dialog {
        id: clockDialog
        objectName: "clockDialog"
        // -1 adds a slide, an item index edits that slide in place.
        property int editingIndex: -1
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        title: qsTr("Clock slide")
        Material.roundedScale: theme.radius
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        onOpened: {
            const editing = editingIndex >= 0 && editingIndex < backend.items.length ? backend.items[editingIndex] : null;
            clockTimeField.text = editing ? editing.timeFormat : "HH:mm";
            clockDateField.text = editing ? editing.dateFormat : "dddd, d MMMM yyyy";
            clockDurationSpin.value = editing ? editing.duration : 8;
            clockRefreshSpin.value = editing ? editing.refresh : 0;
            // A new slide starts from the last style used in this profile.
            clockBackgroundField.text = editing ? editing.slideBackground : backend.lastSlideBackground;
            clockTextColorField.text = editing ? editing.slideTextColor : backend.lastSlideTextColor;
            clockScaleSpin.value = editing ? editing.slideScale : backend.lastSlideScale;
            clockLayoutCombo.currentIndex = win.slideLayoutIndex(editing ? editing.slideLayout : backend.lastSlideLayout);
            clockTimeField.forceActiveFocus();
        }
        onAccepted: {
            const background = clockBackgroundField.text;
            const textColor = clockTextColorField.text;
            const scale = clockScaleSpin.value;
            const layout = win.slideLayoutAt(clockLayoutCombo.currentIndex);
            if (editingIndex >= 0) {
                backend.setClockSlide(editingIndex, clockTimeField.text, clockDateField.text,
                                       clockDurationSpin.value, clockRefreshSpin.value,
                                       background, textColor, scale, layout);
            } else {
                backend.addClockSlide(clockTimeField.text, clockDateField.text, clockDurationSpin.value,
                                       clockRefreshSpin.value, background, textColor, scale, layout);
            }
            editingIndex = -1;
        }

        ColumnLayout {
            implicitWidth: 420
            spacing: 12
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            TextField {
                id: clockTimeField
                objectName: "clockTimeField"
                Layout.fillWidth: true
                placeholderText: qsTr("Time format")
                Material.roundedScale: theme.radius
            }
            TextField {
                id: clockDateField
                objectName: "clockDateField"
                Layout.fillWidth: true
                placeholderText: qsTr("Date format")
                Material.roundedScale: theme.radius
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Duration") }
                SpinBox {
                    id: clockDurationSpin
                    objectName: "clockDurationSpin"
                    from: 2
                    to: 600
                    value: 8
                    Material.roundedScale: theme.radius
                }
                Label { text: qsTr("seconds") }
                Item { Layout.fillWidth: true }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Refresh every") }
                SpinBox {
                    id: clockRefreshSpin
                    objectName: "clockRefreshSpin"
                    from: 0
                    to: 86400
                    value: 0
                    Material.roundedScale: theme.radius
                }
                Label { text: qsTr("seconds (0 = auto)") }
                Item { Layout.fillWidth: true }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Background") }
                TextField {
                    id: clockBackgroundField
                    objectName: "clockBackgroundField"
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                }
                Rectangle {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: Math.min(4, theme.radius)
                    color: win.hexColorOrTransparent(clockBackgroundField.text)
                    border.color: theme.colors.selection
                    Label {
                        anchors.centerIn: parent
                        text: "A"
                        color: win.hexColorOrTransparent(clockTextColorField.text) === "transparent" ? "white" : clockTextColorField.text
                        font.bold: true
                    }
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Text color") }
                TextField {
                    id: clockTextColorField
                    objectName: "clockTextColorField"
                    Layout.fillWidth: true
                    Material.roundedScale: theme.radius
                }
                Rectangle {
                    Layout.preferredWidth: 28
                    Layout.preferredHeight: 28
                    radius: Math.min(4, theme.radius)
                    color: win.hexColorOrTransparent(clockTextColorField.text)
                    border.color: theme.colors.selection
                }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Text size") }
                SpinBox {
                    id: clockScaleSpin
                    objectName: "clockScaleSpin"
                    from: 50
                    to: 200
                    stepSize: 5
                    value: 100
                    Material.roundedScale: theme.radius
                }
                Label { text: "%" }
                Item { Layout.fillWidth: true }
            }
            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label { text: qsTr("Layout") }
                ComboBox {
                    id: clockLayoutCombo
                    objectName: "clockLayoutCombo"
                    Layout.preferredWidth: 190
                    model: [qsTr("Centered"), qsTr("Lower third")]
                    currentIndex: 0
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                }
                Item { Layout.fillWidth: true }
            }
            Label {
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: qsTr("Qt format, for example HH:mm:ss. Text slides support {time}, {date} and {weekday}.")
                color: theme.colors.muted || theme.foreground
                font.pixelSize: 12
            }
        }
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "Space", action: qsTr("Start or stop signage") },
                    { keys: "Ctrl+O", action: qsTr("Add media") },
                    { keys: "Ctrl+U", action: qsTr("Add media by URL") },
                    { keys: "Ctrl+T", action: qsTr("Add a text slide") },
                    { keys: "Ctrl+Shift+T", action: qsTr("Add clock slide") },
                    { keys: "Delete", action: qsTr("Remove the selected item") },
                    { keys: "Ctrl+R", action: qsTr("Scan for TVs") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 72
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
