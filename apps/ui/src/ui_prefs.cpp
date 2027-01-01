#include "ui_prefs.hpp"

#include <QSettings>

namespace dc::ui {

namespace {
QSettings settings() { return QSettings(QStringLiteral("DesktopCapture"), QStringLiteral("dc-ui")); }
} // namespace

UiPrefs::UiPrefs(QObject* parent) : QObject(parent) {
    fineFader_ = settings().value(QStringLiteral("ui/fine_fader"), true).toBool();
}

void UiPrefs::setFineFader(bool on) {
    if (on == fineFader_) return;
    fineFader_ = on;
    auto s = settings();
    s.setValue(QStringLiteral("ui/fine_fader"), on);
    s.sync();
    emit fineFaderChanged();
}

} // namespace dc::ui
