// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 ownCloud GmbH

#pragma once

#include <QByteArray>
#include <QObject>

class QSocketNotifier;

namespace OCC::FileProvider {

/** Reads command lines from a descriptor (the probe's stdin: a terminal, a pipe or a FIFO) on the
 * main thread, without blocking it.
 *
 * Emits line() once per '\n'-terminated line, UTF-8 decoded, without the line end ("\r\n" too);
 * empty lines are skipped. At the end of the stream (every writer closed it) or on a read error,
 * a last unterminated line is emitted, then closed(); nothing is read afterwards.
 * Doesn't own the descriptor.
 */
class ControlChannel : public QObject
{
    Q_OBJECT

public:
    explicit ControlChannel(int fd, QObject *parent = nullptr);
    ~ControlChannel() override;

    bool isClosed() const;

Q_SIGNALS:
    void line(const QString &line);
    void closed();

private:
    void onReadable();
    void emitLine(QByteArray bytes);
    void finish();

    int _fd;
    QSocketNotifier *_notifier;
    QByteArray _buffer;
    bool _closed = false;
};

} // namespace OCC::FileProvider
