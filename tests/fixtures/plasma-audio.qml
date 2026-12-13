import QtQuick
import org.kde.plasma.private.volume

Item {
    VolumeFeedback { id: feedback }
    Timer {
        interval: 1000
        running: true
        onTriggered: {
            if (!feedback.valid) {
                Qt.exit(1);
                return;
            }
            feedback.play(@SINK_INDEX@);
            finish.start();
        }
    }
    Timer {
        id: finish
        interval: 2500
        onTriggered: {
            console.log("plasma-audio: KDE volume feedback submitted");
            Qt.quit();
        }
    }
}
