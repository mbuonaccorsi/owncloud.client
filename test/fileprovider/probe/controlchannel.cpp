// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#include "controlchannel.h"

#include <QLoggingCategory>
#include <QPointer>
#include <QSocketNotifier>

#include <cerrno>
#include <cstring>
#include <utility>

#include <unistd.h>

using namespace OCC::FileProvider;

Q_LOGGING_CATEGORY(lcProbeControl, "fpprobe.control", QtInfoMsg)

ControlChannel::ControlChannel(int fd, QObject *parent)
    : QObject(parent)
    , _fd(fd)
    , _notifier(new QSocketNotifier(fd, QSocketNotifier::Read, this))
{
    connect(_notifier, &QSocketNotifier::activated, this, &ControlChannel::onReadable);
}

ControlChannel::~ControlChannel() = default;

bool ControlChannel::isClosed() const
{
    return _closed;
}

void ControlChannel::onReadable()
{
    if (_closed) {
        return;
    }
    // one read per notification: the notifier fires again while more is pending
    char chunk[4096];
    const ssize_t n = ::read(_fd, chunk, sizeof(chunk));
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
        return;
    }
    if (n <= 0) {
        if (n < 0) {
            qCWarning(lcProbeControl) << "Reading the control channel failed:" << strerror(errno);
        }
        finish();
        return;
    }
    _buffer.append(chunk, n);
    QPointer<ControlChannel> guard(this);
    for (qsizetype end = _buffer.indexOf('\n'); end >= 0; end = _buffer.indexOf('\n')) {
        QByteArray bytes = _buffer.left(end);
        _buffer.remove(0, end + 1);
        emitLine(std::move(bytes));
        // a command may end the probe, and with it this channel
        if (!guard || _closed) {
            return;
        }
    }
}

void ControlChannel::emitLine(QByteArray bytes)
{
    if (bytes.endsWith('\r')) {
        bytes.chop(1);
    }
    if (!bytes.trimmed().isEmpty()) {
        Q_EMIT line(QString::fromUtf8(bytes));
    }
}

void ControlChannel::finish()
{
    _closed = true;
    _notifier->setEnabled(false);
    QPointer<ControlChannel> guard(this);
    if (!_buffer.isEmpty()) {
        emitLine(std::exchange(_buffer, {}));
    }
    if (guard) {
        Q_EMIT closed();
    }
}
