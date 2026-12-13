#include "timeline_qml.hpp"

#include "timeline_canvas.hpp"

#include <qqml.h>

namespace divisi::desktop {

void registerTimelineTypes() {
    qmlRegisterType<ArrangementCanvas>("Divisi.Timeline", 1, 0, "ArrangementCanvas");
    qmlRegisterType<PianoRollCanvas>("Divisi.Timeline", 1, 0, "PianoRollCanvas");
}

} // namespace divisi::desktop
