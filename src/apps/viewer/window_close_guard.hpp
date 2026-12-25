#pragma once

#include "app_model.hpp"
#include <QEvent>
#include <QObject>
#include <QWindow>

namespace orbelio {
class WindowCloseGuard final : public QObject {
    Q_OBJECT
public:
    WindowCloseGuard(QWindow& window, AppModel& model, QObject* parent = nullptr)
        : QObject(parent), window_(window), model_(model) {
        window_.installEventFilter(this);
    }

    bool eventFilter(QObject* watched, QEvent* event) override {
        if (watched == &window_ && event->type() == QEvent::Close && !allowClose_ && model_.hasScene() &&
            model_.gaussianEditsDirty()) {
            event->ignore();
            Q_EMIT closeRequested();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }

    Q_INVOKABLE void confirmClose() {
        allowClose_ = true;
        window_.close();
    }

Q_SIGNALS:
    void closeRequested();

private:
    QWindow& window_;
    AppModel& model_;
    bool allowClose_ = false;
};
} // namespace orbelio
