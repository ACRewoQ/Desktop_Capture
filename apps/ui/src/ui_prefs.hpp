#pragma once

// Settings of this screen only (not the engine's): kept in the user's settings of dc-ui (registry on
// Windows), so the PC and each remote controller can differ. Exposed to QML as "uiPrefs".

#include <QObject>

namespace dc::ui {

class UiPrefs : public QObject {
    Q_OBJECT
    // Hold a fader still for a moment, then it follows at a fifth of the speed (Fader.qml).
    Q_PROPERTY(bool fineFader READ fineFader WRITE setFineFader NOTIFY fineFaderChanged)

public:
    explicit UiPrefs(QObject* parent = nullptr);
    bool fineFader() const { return fineFader_; }
    void setFineFader(bool on);

signals:
    void fineFaderChanged();

private:
    bool fineFader_ = true;
};

} // namespace dc::ui
