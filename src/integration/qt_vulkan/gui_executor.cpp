#include "gui_executor.hpp"
#include <QDebug>
#include <exception>
#include <utility>

namespace orbelio {
bool QtGuiExecutor::tryPost(Task task, std::size_t) {
    if (!task) {
        return false;
    }
    // This QObject outlives the worker; its destruction drops remaining GUI completions.
    return QMetaObject::invokeMethod(
        this,
        [task = std::move(task)]() mutable {
            try {
                task();
            } catch (const std::exception& error) {
                qWarning() << "GUI completion failed:" << error.what();
            } catch (...) {
                qWarning() << "GUI completion failed with an unknown exception";
            }
        },
        Qt::QueuedConnection);
}
}
