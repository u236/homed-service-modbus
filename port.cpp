#include <netinet/tcp.h>
#include <QtEndian>
#include <QEventLoop>
#include <QSerialPort>
#include "logger.h"
#include "device.h"
#include "port.h"

PortThread::PortThread(quint8 portId, const QString &portName, bool tcp, bool rfc, bool debug, DeviceList *devices) : QThread(nullptr), m_mutex(new QMutex), m_portId(portId), m_portName(portName), m_tcp(tcp), m_rfc(rfc), m_debug(debug), m_connected(false), m_rfcMode(RFCMode::Disabled), m_devices(devices)
{
    connect(this, &PortThread::started, this, &PortThread::threadStarted);
    connect(this, &PortThread::finished, this, &PortThread::threadFinished);

    moveToThread(this);
    start();
}

PortThread::~PortThread(void)
{
    quit();
    wait();
    delete m_mutex;
}

void PortThread::init(void)
{
    m_baudRate = 0;

    if (m_device == m_serial)
    {
        if (m_serial->isOpen())
            m_serial->close();

        if (!m_serial->open(QIODevice::ReadWrite))
        {
            logWarning << this << "can't open" << m_serial->portName();
            return;
        }

        logInfo << this << "serial port" << m_serial->portName() << "opened successfully";
        m_serial->clear();
        m_pollTimer->start(0);
    }
    else
    {
        if (m_adddress.isNull() || !m_port)
        {
            logWarning << this << "has invalid connection address or port number";
            return;
        }

        if (m_socket->state() != QAbstractSocket::UnconnectedState)
        {
            m_socket->abort();
            m_connected = false;
        }

        m_socket->connectToHost(m_adddress, m_port);
    }
}

void PortThread::rfcRequest(qint32 baudRate)
{
    QSignalBlocker blocker(m_socket);

    if (!baudRate)
    {
        QByteArray request = QByteArray::fromHex("fffd2c");

        m_socket->write(request);
        request[1] = 0xFC;

        m_socket->waitForBytesWritten();
        m_socket->waitForReadyRead(RFC_REQUEST_TIMEOUT);

        m_rfcMode = m_socket->readAll().contains(request) ? RFCMode::Normal : RFCMode::Simlar;
        return;
    }

    baudRate = qToBigEndian(baudRate);

    switch (m_rfcMode)
    {
        case RFCMode::Normal:
        {
            QByteArray request = QByteArray::fromHex("fffa2c01").append(QByteArray(reinterpret_cast <char*> (&baudRate), 4)).append(0xFF).append(0xF0);

            m_socket->write(request);
            request[3] = 0x65;

            m_socket->waitForBytesWritten();
            m_socket->waitForReadyRead(RFC_REQUEST_TIMEOUT);

            if (m_socket->readAll() != request)
                logDebug(m_debug) << this << "unable to set baud rate" << qFromBigEndian(baudRate);

            break;
        }

        case RFCMode::Simlar:
        {
            QByteArray request = QByteArray::fromHex("55aa55").append(QByteArray(reinterpret_cast <char*> (&baudRate) + 1, 3)).append(0x03);
            char check = 0;

            for (int i = 3; i < request.length(); i++)
                check += request.at(i);

            m_socket->write(request.append(check));
            m_socket->waitForBytesWritten();
            break;
        }

        default:
            break;
    }
}

void PortThread::sendRequest(const Device &device, const QByteArray &request)
{
    Availability availability = device->availability();
    QEventLoop loop;
    QTimer timer;

    connect(this, &PortThread::replyReceived, &loop, &QEventLoop::quit);
    connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);

    m_replyData.clear();
    m_replyTimeout = device->replyTimeout();

    if (m_baudRate != device->baudRate())
    {
        if (m_device == m_serial)
            m_serial->setBaudRate(device->baudRate());
        else
            rfcRequest(device->baudRate());

        m_baudRate = device->baudRate();
    }

    m_device->write(request);
    logDebug(m_debug) << this << "serial data sent:" << request.toHex(':');

    timer.setSingleShot(true);
    timer.start(device->requestTimeout());

    loop.exec();

    if (!timer.isActive())
        device->increaseErrorCount();
    else
        device->resetErrorCount();

    device->setAvailability(!device->errorCount() ? Availability::Online : device->errorCount() > 2 ? Availability::Offline : availability);

    if (availability == device->availability())
        return;

    if (device->availability() == Availability::Offline)
        device->resetPoll();

    emit updateAvailability(device.data());
}

void PortThread::startPoll(void)
{
    m_pollTimer->start(0);
}

void PortThread::threadStarted(void)
{
    m_receiveTimer = new QTimer(this);
    m_resetTimer = new QTimer(this);
    m_pollTimer = new QTimer(this);

    m_serial = new QSerialPort(this);
    m_socket = new QTcpSocket(this);

    if (!m_portName.startsWith("tcp://"))
    {
        m_device = m_serial;

        m_serial->setPortName(m_portName);
        m_serial->setDataBits(QSerialPort::Data8);
        m_serial->setParity(QSerialPort::NoParity);
        m_serial->setStopBits(QSerialPort::OneStop);

        connect(m_serial, &QSerialPort::errorOccurred, this, &PortThread::serialError);
    }
    else
    {
        QList <QString> list = QString(m_portName).remove("tcp://").split(':');

        m_device = m_socket;
        m_adddress = QHostAddress(list.value(0));
        m_port = static_cast <quint16> (list.value(1).toInt());

        connect(m_socket, &QTcpSocket::errorOccurred, this, &PortThread::socketError);
        connect(m_socket, &QTcpSocket::connected, this, &PortThread::socketConnected);
        connect(m_socket, &QTcpSocket::disconnected, this, &PortThread::socketDisconnected);
    }

    connect(m_device, &QIODevice::readyRead, this, &PortThread::startTimer);
    connect(m_receiveTimer, &QTimer::timeout, this, &PortThread::readyRead);
    connect(m_resetTimer, &QTimer::timeout, this, &PortThread::reset);
    connect(m_pollTimer, &QTimer::timeout, this, &PortThread::poll);

    connect(this, &QThread::finished, m_resetTimer, &QTimer::deleteLater);
    connect(this, &QThread::finished, m_socket, &QTcpSocket::deleteLater);

    m_receiveTimer->setSingleShot(true);
    m_resetTimer->setSingleShot(true);
    m_pollTimer->setSingleShot(true);

    init();
}

void PortThread::threadFinished(void)
{
    m_pollTimer->stop();

    if (!m_connected)
        return;

    m_socket->disconnectFromHost();
}

void PortThread::serialError(QSerialPort::SerialPortError error)
{
    QList <QSerialPort::SerialPortError> list = {QSerialPort::DeviceNotFoundError, QSerialPort::PermissionError, QSerialPort::WriteError, QSerialPort::ReadError, QSerialPort::ResourceError};

    if (!list.contains(error))
        return;

    logWarning << this << "serial port error:" << error;

    if (m_serial->isOpen())
        m_serial->close();

    m_resetTimer->start(RESET_TIMEOUT);
    m_pollTimer->stop();
}

void PortThread::socketError(QAbstractSocket::SocketError error)
{
    logWarning << this << "connection error:" << error;
    m_resetTimer->start(RESET_TIMEOUT);
    m_pollTimer->stop();
    m_connected = false;
}

void PortThread::socketConnected(void)
{
    int descriptor = m_socket->socketDescriptor(), keepAlive = 1, interval = 10, count = 2, timeout = 30000;

    setsockopt(descriptor, SOL_SOCKET, SO_KEEPALIVE, &keepAlive, sizeof(keepAlive));
    setsockopt(descriptor, SOL_TCP, TCP_KEEPIDLE, &interval, sizeof(interval));
    setsockopt(descriptor, SOL_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
    setsockopt(descriptor, SOL_TCP, TCP_KEEPCNT, &count, sizeof(count));
    setsockopt(descriptor, SOL_TCP, TCP_USER_TIMEOUT, &timeout, sizeof(timeout));

    logInfo << this << "successfully connected to" << QString("%1:%2").arg(m_adddress.toString()).arg(m_port);

    if (m_rfc)
        rfcRequest();

    m_resetTimer->stop();
    m_pollTimer->start(0);
    m_connected = true;
}

void PortThread::socketDisconnected(void)
{
    logWarning << this << "disconnected";
    m_resetTimer->start(RESET_TIMEOUT);
    m_pollTimer->stop();
    m_connected = false;
}

void PortThread::startTimer(void)
{
    m_replyData.append(m_device->readAll());
    m_receiveTimer->start(m_replyTimeout);
}

void PortThread::readyRead(void)
{
    if (m_replyData.length() < 4)
        return;

    logDebug(m_debug) << this << "serial data received:" << m_replyData.toHex(':');
    emit replyReceived();
}

void PortThread::reset(void)
{
    init();
}

void PortThread::poll(void)
{
    QByteArray request;
    qint64 nextPoll = -1;

    if ((m_device == m_serial ? !m_serial->isOpen() : !m_connected) || !m_mutex->tryLock())
        return;

    for (int i = 0; i < m_devices->count(); i++)
    {
        const Device &device = m_devices->at(i);
        bool check = false;

        if (device->portId() != m_portId || !device->active())
            continue;

        device->modbus()->setTcp(m_tcp);

        while (!device->actionQueue().isEmpty())
        {
            request = device->actionQueue().dequeue();

            while (device->availability() != Availability::Offline)
            {
                sendRequest(device, request);

                if (device->errorCount())
                    continue;

                break;
            }

            device->actionFinished();
            device->stopPoll();
            check = true;
        }

        if (!device->polling())
        {
            qint64 now = QDateTime::currentMSecsSinceEpoch();

            if (device->pollTime() + device->pollInterval() > now && !check)
                continue;

            device->setPollTime(now);
            device->startPoll();
        }

        while (device->polling())
        {
            request = device->pollRequest();

            if (request.isEmpty())
                break;

            sendRequest(device, request);

            if (device->errorCount())
            {
                if (device->availability() == Availability::Offline)
                    device->resetPoll();

                break;
            }

            device->parseReply(m_replyData);

            if (check)
                continue;

            break;
        }
    }

    for (int i = 0; i < m_devices->count(); i++)
    {
        const Device &device = m_devices->at(i);
        qint64 time;

        if (device->portId() != m_portId || !device->active())
            continue;

        time = device->polling() || !device->actionQueue().isEmpty() ? 0 : device->pollTime() + device->pollInterval();

        if (nextPoll >= 0 && nextPoll <= time)
            continue;

        nextPoll = time;
    }

    m_mutex->unlock();

    if (nextPoll >= 0)
    {
        qint64 now = QDateTime::currentMSecsSinceEpoch();
        m_pollTimer->start(nextPoll > now ? nextPoll - now : 0);
    }
}
