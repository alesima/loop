import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtMultimedia

// The rendered loop, playing in the window. Main.qml loads this through a
// Loader only while a current loop.mp4 exists, so QtMultimedia (and this
// file) cost nothing at startup, and the player goes away again as soon as
// the playlist moves on from the rendered file. Layout only, like Main.qml:
// the source comes from the backend, and the look from the live theme.
Item {
    LayoutMirroring.enabled: Qt.application.layoutDirection === Qt.RightToLeft
    LayoutMirroring.childrenInherit: true

    MediaPlayer {
        id: player
        objectName: "previewPlayer"
        source: backend.previewUrl
        videoOutput: videoOutput
        // A preview is a visual check (cut text, wrong color, wrong order);
        // playing the loop's sound in the room would only surprise.
        audioOutput: AudioOutput { muted: true }
        loops: MediaPlayer.Infinite
        autoPlay: true
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 8

        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            radius: theme.radius
            color: "black"

            VideoOutput {
                id: videoOutput
                objectName: "previewVideo"
                anchors.fill: parent
                fillMode: VideoOutput.PreserveAspectFit
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 12

            Button {
                objectName: "previewPlayButton"
                text: player.playing ? qsTr("Pause") : qsTr("Play")
                Material.roundedScale: theme.radius
                focusPolicy: Qt.NoFocus
                enabled: player.duration > 0
                onClicked: player.playing ? player.pause() : player.play()
            }
            Slider {
                objectName: "previewScrub"
                Layout.fillWidth: true
                from: 0
                to: player.duration
                value: player.position
                enabled: player.duration > 0
                onMoved: player.position = value
            }
        }
    }
}
