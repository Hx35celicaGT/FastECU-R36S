// Modified for FastECU-R36S (R36S handheld running Arch R) by Victor, 2026.
// See CHANGES-R36S.md for what changed. Original FastECU: https://github.com/miikasyvanen/fastecu-oem (GPLv3).
#include "J2534_linux.h"

J2534::J2534()
{

}

J2534::~J2534()
{

}

QString J2534::open_serial_port(QString serial_port)
{
    if (opened_serial_port != serial_port){
        if (!(serial->isOpen() && serial->isWritable())){
            serial->setPortName(serial_port);
            serial->setBaudRate(serial_port_baudrate.toDouble());
            serial->setDataBits(QSerialPort::Data8);
            serial->setStopBits(QSerialPort::OneStop);
            serial->setParity(QSerialPort::NoParity);
            serial->setFlowControl(QSerialPort::NoFlowControl);

            if (serial->open(QIODevice::ReadWrite)){
                //serial->setDataTerminalReady(setDataTerminalReady);
                //serial->setRequestToSend(setRequestToSend);
                serial->clearError();
                serial->clear();
                rx_buf.clear();
                serial->flush();
                opened_serial_port = serial_port;
                //connect(serial, SIGNAL(readyRead()), this, SLOT(ReadSerialDataSlot()), Qt::DirectConnection);
                qRegisterMetaType<QSerialPort::SerialPortError>();
                connect(serial, SIGNAL(errorOccurred(QSerialPort::SerialPortError)), this, SLOT(handle_error(QSerialPort::SerialPortError)));

                emit LOG_D("Linux j2534 serial port '" + serial_port + "' is open at baudrate " + serial_port_baudrate, true, true);
                return opened_serial_port;
            }
            else
            {
                emit LOG_D("Couldn't open Linux j2534 serial port '" + serial_port + "'", true, true);
                return NULL;
            }

        }
        else{
            emit LOG_D("Linux j2534 serial port '" + serial_port + "' is already opened", true, true);
            return opened_serial_port;
        }
    }

    return opened_serial_port;
}

void J2534::close_serial_port()
{
    if (serial->isOpen())
    {
        serial->close();
        delay(100);
    }
    jack_open = false;   // R36S: the jack channel closes with the port
    jack_rx.clear();
    rx_buf.clear();
    opened_serial_port = "";
}

bool J2534::is_serial_port_open()
{
    return serial->isOpen();
}

QByteArray J2534::read_serial_data(uint32_t datalen, uint16_t timeout)
{
    QByteArray ReceivedData;

    if (serial->isOpen())
    {
        // R36S: take everything waiting on the port in one go and keep the extra in rx_buf,
        // instead of one byte plus a full event-loop pass at a time. Byte by byte, the R36S
        // could not keep up with the ECU + jack stream and logging fell further behind.
        QElapsedTimer quiet;
        quiet.start();
        while ((uint32_t)rx_buf.length() < datalen)
        {
            if (serial->bytesAvailable())
            {
                rx_buf.append(serial->readAll());
                quiet.restart();
                continue;
            }
            if (quiet.elapsed() >= timeout)
                break;
            QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
        }
        ReceivedData = rx_buf.left(datalen);
        rx_buf.remove(0, ReceivedData.length());
    }

    return ReceivedData;
}

int J2534::write_serial_data(QByteArray output)
{
    QByteArray received;
    QByteArray msg;
    long result = STATUS_NOERROR;

    if (serial->isOpen())
    {
        //emit LOG_D("Send J2534 msg:" << parseMessageToHex(output);
        for (int i = 0; i < output.length(); i++)
        {
            msg.clear();
            msg.append(output.at(i));
            serial->write(msg, 1);
        }

        return result;
    }

    return 1;
}

QByteArray J2534::write_serial_iso14230_data(QByteArray output)
{
    uint8_t chk_sum = 0;
    uint8_t msglength = output.length();

    output.insert(0, 0x80);
    output.insert(1, 0x10);
    output.insert(2, 0xFC);
    output.insert(3, msglength);

    for (int i = 0; i < output.length(); i++)
    {
        chk_sum = chk_sum + output.at(i);
    }
    output.append(chk_sum);

    return output;
}

bool J2534::get_is_tx_done()
{
    return is_tx_done;
}


// R36S: hand over the 2.5 mm jack bytes collected so far
QByteArray J2534::take_jack_data()
{
    QByteArray out = jack_rx;
    jack_rx.clear();
    return out;
}


// R36S: read until 'end' arrives, but give up after 'max' bytes. A real adapter text reply is a short
// line; binary 2.5 mm jack data that happens to contain "arr", "arm" ... would otherwise keep these
// loops reading for as long as the jack streams (a logging stall). True = 'end' was found.
bool J2534::r36s_read_line(QByteArray &buf, uint8_t end, int max, unsigned long timeout)
{
    while (buf.isEmpty() || (uint8_t)buf.at(buf.length() - 1) != end)
    {
        if (buf.length() >= max)
            return false;
        QByteArray more = read_serial_data(1, timeout);
        if (more.isEmpty())
            return false;
        buf.append(more);
    }
    return true;
}

// R36S: close the 2.5 mm jack channel (Logging off) so its data doesn't pile up unread,
// then drop whatever already arrived. It is opened again by the next take_jack_data().
void J2534::close_jack()
{
    if (!jack_open)
        return;
    PassThruDisconnect(9);
    delay(30);
    serial->clear(QSerialPort::Input);
    jack_open = false;
    jack_rx.clear();
    rx_buf.clear();
}


QString J2534::parseMessageToHex(QByteArray received)
{
    QByteArray msg;

    for (int i = 0; i < received.length(); i++)
    {
        msg.append(QString("%1 ").arg((uint8_t)received.at(i),2,16,QLatin1Char('0')).toUtf8());
    }

    return msg;
}

uint32_t J2534::parse_ts(const char *data)
{
    uint32_t timestamp = 0;
    memcpy(&timestamp, data, 4);
    //if (littleEndian)
    //    timestamp = bswap(timestamp);
    return timestamp;
}

long J2534::PassThruOpen(const void *pName, unsigned long *pDeviceID)
{
    QByteArray output;
    QByteArray received;
    QByteArray check_result = "ar";
    QString name = (char*)pName;
    unsigned long *devID = (unsigned long*)pDeviceID;
    long result = ERR_NOT_SUPPORTED;

    pDeviceID = 0;
    emit LOG_D("Open J2534 device " + name + " with ID: " + QString::number(*devID), true, true);

    // R36S: right after a plug-in, or after a failed try, the Tactrix can miss the first "ata"
    // or answer late. One try with 50 ms made Connect fail with no message (R36S 2026-12-11).
    // Up to 3 tries, stale bytes thrown away first, 200 ms to answer.
    for (int attempt = 1; attempt <= 3; attempt++)
    {
        serial->clear(QSerialPort::Input);
        rx_buf.clear();
        output = "ata\r\n";
        emit LOG_D("Send data: " + parseMessageToHex(output), true, true);
        write_serial_data(output);
        received = read_serial_data(7, 200);
        emit LOG_D("Result check against " + check_result + ": " + parseMessageToHex(received), true, true);
        if (received.startsWith(check_result))
        {
            emit LOG_D("Result check OK", true, true);
            result = STATUS_NOERROR;
            break;
        }
        emit LOG_D("Result check failed, try " + QString::number(attempt) + " of 3", true, true);
        delay(300);
    }

    return result;
}

long J2534::PassThruClose(unsigned long DeviceID)
{
    QByteArray output;
    QByteArray received;
    long result = STATUS_NOERROR;

    //emit LOG_D("Close J2534 device ID:" << DeviceID;

    output = "atz\r\n";
    //emit LOG_D("Send data:" << output;
    write_serial_data(output);
    received = read_serial_data(8, 50);
    //emit LOG_D("Received:" << received;
    close_serial_port();

    return result;
}

long J2534::PassThruConnect(unsigned long DeviceID, unsigned long ProtocolID, unsigned long Flags, unsigned long Baudrate, unsigned long *pChannelID)
{
    QByteArray output;
    QByteArray received;
    unsigned long chanID = (unsigned long)pChannelID;
    long result = STATUS_NOERROR;

    switch ((int)ProtocolID) {
    case ISO9141:
        pChannelID = (unsigned long*)ISO9141;
        break;
    case ISO14230:
        pChannelID = (unsigned long*)ISO14230;
        break;
    case CAN:
        pChannelID = (unsigned long*)CAN;
        break;
    case ISO15765:
        pChannelID = (unsigned long*)ISO15765;
        break;
    case CAN_CH1:
        pChannelID = (unsigned long*)CAN_CH1;
        break;
    case 9:   // R36S: OP2 2.5 mm jack (receive-only serial, Innovate MTS)
        pChannelID = (unsigned long*)9;
        break;                
    default:
        return 0;//J2534_ERR_INVALID_PROTOCOL_ID;
    }

    output.clear();
    QString str = "ato" + QString::number(ProtocolID) + " " + QString::number(Flags) + " " + QString::number(Baudrate) + " " + QString::number(ProtocolID) + "\r\n";
    output.append(str.toUtf8());
    //emit LOG_D("Send data:" << output;
    write_serial_data(output);
    received = read_serial_data(100, 50);
    emit LOG_D("Connect received: " + parseMessageToHex(received) + " " + received + " " + QString::number(chanID), true, true);

    return result;
}

long J2534::PassThruDisconnect(unsigned long ChannelID)
{
    QByteArray output;
    QByteArray received;
    long result = STATUS_NOERROR;

    //emit LOG_D("Disconnect J2534 device in channel:" << ChannelID;

    output.clear();
    QString str = "atc" + QString::number(ChannelID) + "\r\n";
    output.append(str.toUtf8());
    //emit LOG_D("Send data:" << output;
    write_serial_data(output);
    received = read_serial_data(100, 50);
    //emit LOG_D("Received:" << received;

    return result;
}

long J2534::PassThruReadMsgs(unsigned long ChannelID, PASSTHRU_MSG *pMsg, unsigned long *pNumMsgs, unsigned long Timeout)
{
    QByteArray received;
    QByteArray msg;
    long result = STATUS_NOERROR;
    unsigned long msg_cnt = 0;
    unsigned long chunk_cnt = 0;
    uint8_t msg_type = 0;
    uint32_t msg_index = 0;
    QString msg_type_string = 0;
    unsigned long msg_byte_cnt = 0;
    bool stop_reading = false;
    QElapsedTimer read_timer;   // R36S: jack frames keep arriving, so give up after Timeout anyway
    read_timer.start();

    received = read_serial_data(3, Timeout);
    //emit LOG_D("Recieved data: " + parseMessageToHex(received), true, true);
    while (received.length() > 0 && is_serial_port_open())
    {
        // R36S: never stay in here longer than 10 x Timeout, whatever arrives (the ECU streams
        // non-stop, so a reply whose end was missed would keep this loop going)
        if (read_timer.elapsed() > (qint64)Timeout * 10)
        {
            emit LOG_W(QString("R36S: Tactrix read stopped after %1 ms, %2 bytes of a reply dropped")
                       .arg(read_timer.elapsed()).arg(msg_index), true, true);
            break;
        }
        //added 11-6-2026
        // R36S: resync. Every adapter message starts with "ar". If a byte was lost the old
        // code kept appending to a buffer that never started with "ar" and never returned.
        if (!received.startsWith("ar"))
        {
            int at = received.indexOf("ar");
            if (at > 0)
                received.remove(0, at);
            else
                received = received.endsWith('a') ? QByteArray("a") : QByteArray();
            QByteArray more = read_serial_data(3, Timeout);
            if (more.isEmpty())
                break;
            received.append(more);
            continue;
        }
        if (received.length() < 3)
        {
            QByteArray more = read_serial_data(3 - received.length(), Timeout);
            if (more.isEmpty())
                break;
            received.append(more);
            continue;
        }

        ///added

        //emit LOG_D("Message header: " + parseMessageToHex(received), true, true);
        if (received.at(0) == 0x61 && received.at(1) == 0x72)
        {
            if (received.at(2) == 'o') // ACK 0x6f
            {
                read_serial_data(2, Timeout);
                //emit LOG_D("Sent msg ACK: " + parseMessageToHex(received), true, true);
                received.clear();
                msg_ack = true;
            }
            else if (received.at(2) == 'e') // error 0x65
            {
                while ((uint8_t)received.at(received.length() - 1) == 0x0d)
                    received.append(read_serial_data(1, Timeout));
                //emit LOG_D("Error sending message: " + parseMessageToHex(received), true, true);
                received.clear();
            }
            else if (received.at(2) == 'm') // 0x6d
            {
                received.append(read_serial_data(2, Timeout));
                msg.clear();
                if (!r36s_read_line(msg, 0x20, 16, Timeout))
                {
                    received = received.mid(2) + msg;   // R36S: not a real "arm" reply, resync
                    continue;
                }
                received.append(msg);
                periodic_msg_id = msg.remove(msg.length()-1, 1).toULong();

                if (!r36s_read_line(msg, 0x0a, 64, Timeout))
                {
                    received = received.mid(2) + msg;
                    continue;
                }
                received.append(msg);
                msg = read_serial_data(msg_byte_cnt, Timeout);
                received.append(msg);

                msg_index = 0;
                //emit LOG_D("Periodic msg response: " + parseMessageToHex(received), true, true);
            }
            else if (received.at(2) == 'r') // 0x72
            {
                if (!r36s_read_line(received, 0x0a, 64, Timeout))
                {
                    received.remove(0, 2);   // R36S: binary jack bytes that only looked like "arr", resync
                    continue;
                }
                for (int i = 0; i < received.length(); i++)
                    pMsg->Data[i] = (uint8_t)received.at(i);
                pMsg->DataSize = received.length();

                //emit LOG_D("vBatt msg response: " + parseMessageToHex(received), true, true);
                return STATUS_NOERROR;
            }
            else if (received.at(2) == 'w') // 0x77
            {
                if (!r36s_read_line(received, 0x0a, 64, Timeout))
                {
                    received.remove(0, 2);   // R36S: binary jack bytes that only looked like "arw", resync
                    continue;
                }
                for (int i = 0; i < received.length(); i++)
                    pMsg->Data[i] = (uint8_t)received.at(i);
                pMsg->DataSize = received.length();

                //emit LOG_D("Five baud init msg response: " + parseMessageToHex(received), true, true);
                return STATUS_NOERROR;
            }
            else if (received.at(2) == 'y') // 0x79
            {
                received.append(read_serial_data(2, Timeout));
                msg.clear();
                if (!r36s_read_line(msg, 0x20, 16, Timeout))
                {
                    received = received.mid(2) + msg;   // R36S: not a real "ary" reply, resync
                    continue;
                }
                received.append(msg);
                msg_byte_cnt = msg.remove(msg.length()-1, 1).toInt();
                if (msg_byte_cnt > 255)
                {
                    received.clear();
                    continue;
                }

                if (!r36s_read_line(msg, 0x0a, 64, Timeout))
                {
                    received = received.mid(2) + msg;
                    continue;
                }
                received.append(msg);
                msg = read_serial_data(msg_byte_cnt, Timeout);
                received.append(msg);

                msg_index = 0;
                for (unsigned long i = 0; i < msg_byte_cnt; i++)
                    pMsg->Data[msg_index++] = (uint8_t)msg.at(i);

                pMsg->RxStatus = NORM_MSG;
                pMsg->DataSize = msg_index;
                msg_cnt++;
                //emit LOG_D("Fast init msg response: " + parseMessageToHex(received), true, true);
            }
            
            else if (received.at(2) == '9')   // R36S: 2.5 mm jack frame: "ar9" <len> <type> <data>
            {
                QByteArray frame = received.mid(3);           // anything already read past "ar9"
                if (frame.isEmpty())
                    frame = read_serial_data(1, Timeout);
                if (frame.isEmpty())
                    break;
                int len = (uint8_t)frame.at(0);
                if (frame.length() < len + 1)
                    frame.append(read_serial_data(len + 1 - frame.length(), Timeout));
                if (frame.length() < len + 1)
                    break;                                     // timed out inside the frame
                if (len > 1 && (uint8_t)frame.at(1) == NORM_MSG)
                    jack_rx.append(frame.mid(2, len - 1));     // data; start/end frames only carry a timestamp
                if (jack_rx.size() > 65536)
                    jack_rx.remove(0, jack_rx.size() - 65536); // nobody is taking it: keep the newest
                received = frame.mid(len + 1);                 // bytes read past this frame
                // R36S: give up only between ECU replies. Giving up halfway through a long
                // K-line reply threw away its first 32-byte pieces and that log row was lost.
                if (read_timer.elapsed() > (qint64)Timeout && msg_index == 0)
                    break;
                if (read_timer.elapsed() > (qint64)Timeout * 10)
                    break;                                     // R36S: never stay in here longer than this
            }

            else if (received.at(2) == '3' || received.at(2) == '4' || received.at(2) == '5' || received.at(2) == '6')
            {
                received.append(read_serial_data(2, Timeout));
                msg_byte_cnt = received.at(3) - 1;
                msg_type = received.at(4);
                switch (msg_type) {
                    case NORM_MSG:
                        msg_type_string = "NORM_MSG";
                        break;
                    case START_OF_MESSAGE:
                        msg_type_string = "START_OF_MESSAGE";
                        break;
                    case TX_DONE_MSG:
                        msg_type_string = "TX_DONE_MSG";
                        break;
                    case TX_LB_MSG:
                        msg_type_string = "TX_LB_MSG";
                        break;
                    case RX_MSG_END_IND:
                        msg_type_string = "RX_MSG_END_IND";
                        break;
                    case EXT_ADDR_MSG_END_IND:
                        msg_type_string = "EXT_ADDR_MSG_END_IND";
                        break;
                    case LB_MSG_END_IND:
                        msg_type_string = "LB_MSG_END_IND";
                        break;
                    case NORM_MSG_START_IND:
                        msg_type_string = "NORM_MSG_START_IND";
                        break;
                    case TX_LB_START_IND:
                        msg_type_string = "TX_LB_START_IND";
                        break;
                    default:
                        //emit LOG_D("HEADER" << parseMessageToHex(received);
                        break;
                }
                //emit LOG_D("Message received at channel: " + QString::number(ChannelID) + ", size is: " + QString::number(msg_byte_cnt) + " and message type: " + msg_type_string + " (0x" + QString::number(msg_type, 16) + ")", true, true);

                if (msg_type == START_OF_MESSAGE)
                {
                    msg_index = 0;
                    msg_cnt++;
                    //emit LOG_D("START_OF_MESSAGE: " + parseMessageToHex(received), true, true);
                }

                if (msg_type == TX_DONE_MSG)
                {
                    pMsg->RxStatus = TX_DONE_MSG;
                    received.append(read_serial_data(msg_byte_cnt, Timeout));
                    msg_index = 0;
                    msg_cnt = 0;
                    //emit LOG_D("TX_DONE_MSG: " + parseMessageToHex(received), true, true);
                    received.clear();
                    is_tx_done = true;
                }
                if (msg_type == TX_LB_START_IND)
                {
                    pMsg->RxStatus = TX_LB_START_IND;
                    received.append(read_serial_data(msg_byte_cnt, Timeout));
                    msg_index = 0;
                    msg_cnt = 0;
                    //emit LOG_D("TX_LB_START_IND: " + parseMessageToHex(received), true, true);
                    received.clear();
                }
                if (msg_type == TX_LB_MSG)
                {
                    pMsg->RxStatus = TX_LB_MSG;
                    received.append(read_serial_data(msg_byte_cnt, Timeout));
                    msg_index = 0;
                    msg_cnt = 0;
                    //emit LOG_D("TX_LB_MSG: " + parseMessageToHex(received), true, true);
                    received.clear();
                }
                if (msg_type == LB_MSG_END_IND)
                {
                    pMsg->RxStatus = LB_MSG_END_IND;
                    received.append(read_serial_data(msg_byte_cnt, Timeout));
                    msg_index = 0;
                    msg_cnt = 0;
                    //emit LOG_D("LB_MSG_END_IND: " + parseMessageToHex(received), true, true);
                    received.clear();
                }
                if (msg_type == NORM_MSG_START_IND)
                {
                    pMsg->RxStatus = NORM_MSG_START_IND;
                    received.append(read_serial_data(msg_byte_cnt, Timeout));

                    msg_index = 0;
                    msg_cnt++;
                    chunk_cnt = 0;

                    //emit LOG_D("NORM_MSG_START_IND: " + parseMessageToHex(received), true, true);
                    received.clear();
                }
                if (msg_type == NORM_MSG || msg_type == START_OF_MESSAGE)
                {
                    pMsg->RxStatus = NORM_MSG;

                    received.append(read_serial_data(msg_byte_cnt, Timeout));
                    //emit LOG_D("NORM_MSG: " + parseMessageToHex(received), true, true);

                    if (received.at(2) == '5' || received.at(2) == '6')
                    {
                        msg_byte_cnt -= 4;
                        if (chunk_cnt)
                            msg_byte_cnt -= 4;
                    }
                    //emit LOG_D("Message byte count: " + QString::number(msg_byte_cnt), true, true);
                    for (unsigned long i = 0; i < msg_byte_cnt; i++)
                    {
                        if ((received.at(2) == '3' || received.at(2) == '4') && msg_index < PASSTHRU_MSG_DATA_SIZE)   // R36S: never past the end of Data
                            pMsg->Data[msg_index++] = (uint8_t)received.at(i + 5);
                        if (received.at(2) == '5' || received.at(2) == '6')
                        {
                            if (chunk_cnt)
                                pMsg->Data[msg_index++] = (uint8_t)received.at(i + 13);
                            else
                                pMsg->Data[msg_index++] = (uint8_t)received.at(i + 9);
                        }
                    }
                    chunk_cnt++;

                    if (received.at(2) == '5')
                    {
                        char data[4];
                        data[0] = (uint8_t)received.at(8);
                        data[1] = (uint8_t)received.at(7);
                        data[2] = (uint8_t)received.at(6);
                        data[3] = (uint8_t)received.at(5);
                        pMsg->Timestamp = parse_ts(data);
                        pMsg->DataSize = msg_index;
                        msg_cnt++;
                        stop_reading = true;
                    }
                    received.clear();
                }
                if (msg_type == RX_MSG_END_IND)
                {
                    pMsg->RxStatus = RX_MSG_END_IND;

                    received.append(read_serial_data(msg_byte_cnt, Timeout));

                    if (received.at(2) == '6')
                    {
                        msg_byte_cnt -= 4;
                        if (chunk_cnt)
                            msg_byte_cnt -= 4;
                        for (unsigned long i = 0; i < msg_byte_cnt; i++)
                        {
                            if (chunk_cnt)
                                pMsg->Data[msg_index++] = (uint8_t)received.at(i + 13);
                            else
                                pMsg->Data[msg_index++] = (uint8_t)received.at(i + 9);
                        }
                    }
                    char data[4];
                    data[0] = (uint8_t)received.at(8);
                    data[1] = (uint8_t)received.at(7);
                    data[2] = (uint8_t)received.at(6);
                    data[3] = (uint8_t)received.at(5);
                    pMsg->Timestamp = parse_ts(data);
                    pMsg->DataSize = msg_index;
                    msg_cnt++;

                    received.clear();
                    stop_reading = true;
                }
            }
            else
                received.remove(0, 2);   // R36S: unknown "ar?" header, resync
        }
        if (!stop_reading)
        {
            QByteArray response = read_serial_data(3, Timeout);
            if (response.length() > 0)
            {
                //emit LOG_D("Added response: " + parseMessageToHex(response), true, true);
                received.append(response);
            }
            else
                received.clear();
        }
        //emit LOG_D("Parsing read messages:" << received.length() << received << parseMessageToHex(received);
    }

    *pNumMsgs = msg_cnt;
    received.clear();
    return result;
}

long J2534::PassThruWriteMsgs(unsigned long ChannelID, const PASSTHRU_MSG *pMsg, unsigned long *pNumMsgs, unsigned long Timeout)
{
    QByteArray output;
    QByteArray received;
    long result = STATUS_NOERROR;

    for (unsigned long msg_index = 0; msg_index < *pNumMsgs; msg_index++)
    {
        output.clear();
        QString str = "att" + QString::number(ChannelID) + " " + QString::number(pMsg->DataSize) + " " + QString::number(pMsg->TxFlags) + "\r\n";
        output.append(str.toUtf8());
        for (unsigned long i = 0; i < pMsg->DataSize; i++)
        {
            output.append(pMsg->Data[i]);
        }
        write_serial_data(output);
        pMsg++;
        is_tx_done = false;
    }

    return result;
}

long J2534::PassThruStartPeriodicMsg(unsigned long ChannelID, const PASSTHRU_MSG *pMsg, unsigned long *pMsgID, unsigned long TimeInterval)
{
    PASSTHRU_MSG rxmsg;
    unsigned long numRxMsg;
    unsigned long timeout = 10;

    QByteArray output;
    long result = STATUS_NOERROR;

    output.clear();
    QString str = "atm" + QString::number(ChannelID) + " " + QString::number(TimeInterval * 1000) + " 0 " + QString::number(pMsg->TxFlags) + " " + QString::number(pMsg->DataSize) + "\r\n";
    output.append(str.toUtf8());
    for (unsigned long i = 0; i < pMsg->DataSize; i++)
    {
        output.append(pMsg->Data[i]);
    }

    write_serial_data(output);
    //PassThruReadMsgs(ChannelID, &rxmsg, &numRxMsg, timeout);

    *pMsgID = periodic_msg_id;

    return result;
}

long J2534::PassThruStopPeriodicMsg(unsigned long ChannelID, unsigned long MsgID)
{
    QByteArray output;
    long result = STATUS_NOERROR;

    QString str = "atn" + QString::number(ChannelID) + " " + QString::number(MsgID) + "\r\n";
    output.append(str.toUtf8());

    write_serial_data(output);

    return result;
}

long J2534::PassThruStartMsgFilter(unsigned long ChannelID, unsigned long FilterType, const PASSTHRU_MSG *pMaskMsg, const PASSTHRU_MSG *pPatternMsg, const PASSTHRU_MSG *pFlowControlMsg, unsigned long *pMsgID)
{
    QByteArray output;
    QByteArray received;
    long result = STATUS_NOERROR;

    output.clear();
    QString str = "atf" + QString::number(ChannelID) + " " + QString::number(FilterType) + " " + QString::number(pMaskMsg->TxFlags) + " " + QString::number(pMaskMsg->DataSize);
    output.append(str.toUtf8());
    output.append("\r\n");

    for (unsigned long  i = 0; i < pMaskMsg->DataSize; i++)
    {
        output.append(pMaskMsg->Data[i]);
    }
    for (unsigned long  i = 0; i < pPatternMsg->DataSize; i++)
    {
        output.append(pPatternMsg->Data[i]);
    }
    if (pFlowControlMsg)
    {
        for (unsigned long  i = 0; i < pFlowControlMsg->DataSize; i++)
        {
            output.append(pFlowControlMsg->Data[i]);
        }
    }
    //emit LOG_D("Send data:" << parseMessageToHex(output);
    write_serial_data(output);
    received = read_serial_data(100, 50);
    //emit LOG_D("Received:" << received;

    return result;
}

long J2534::PassThruStopMsgFilter(unsigned long ChannelID, unsigned long MsgID)
{
    long result = STATUS_NOERROR;

    return result;
}

long J2534::PassThruSetProgrammingVoltage(unsigned long DeviceID, unsigned long Pin, unsigned long Voltage)
{
    QByteArray output;
    QByteArray received;
    long result = STATUS_NOERROR;

    output.clear();
    QString str = "atv" + QString::number(Pin) + " " + QString::number(Voltage) + "\r\n";
    output.append(str.toUtf8());
    write_serial_data(output);
    //received = read_serial_data(5, 50);

    return result;
}

long J2534::PassThruReadVersion(char *pApiVersion,char *pDllVersion,char *pFirmwareVersion,unsigned long DeviceID)
{
    QByteArray output;
    QByteArray received;
    const char *fw_version = "Main code version: 1.17.4877";
    long result = STATUS_NOERROR;

    strncpy(pApiVersion, API_VERSION, strlen(API_VERSION));
    strncpy(pDllVersion, DLL_VERSION, strlen(DLL_VERSION));
    //strncpy(pFirmwareVersion, fw_version, strlen(fw_version));

    output = "\r\n\r\nati\r\n";
    emit LOG_D("Sent: " + parseMessageToHex(output), true, true);
    write_serial_data(output);
    delay(50);
    received = read_serial_data(50, 100);
    emit LOG_D("Response: " + parseMessageToHex(received), true, true);
    QString response = QString::fromUtf8(received);
    QStringList fw_ver = response.split("ari ");
    fw_ver = fw_ver.at(fw_ver.length()-1).split("\r\n");
    std::string fw_ver_str = fw_ver.at(0).toUtf8().data();
    char *str = fw_ver.at(0).toUtf8().data();
    strncpy(pFirmwareVersion, str, strlen(str));

    return result;
}

long J2534::PassThruGetLastError(char *pErrorDescription)
{
    long result = STATUS_NOERROR;

    return result;
}

int J2534::is_valid_sconfig_param(SCONFIG s)
{
    switch (s.Parameter)
    {
    case P1_MIN:
    case P2_MIN:
    case P3_MAX:
    case P4_MAX:
        return 0;
        break;
    default:
        return 1;
    }
}

void J2534::dump_sbyte_array(const SBYTE_ARRAY* s)
{
    //emit LOG_D("SBYTE_ARRAY size =" << s->NumOfBytes;
    //DBGPRINT(("SBYTE_ARRAY size=%u\n",s->NumOfBytes));
    //DBGDUMP((s->BytePtr,s->NumOfBytes,0));
}

void J2534::dump_sconfig_param(SCONFIG s)
{
    char paramName[128];

    switch (s.Parameter)
    {
    case DATA_RATE:
        strcpy(paramName,"DATA_RATE");
        break;
    case LOOPBACK:
        strcpy(paramName,"LOOPBACK");
        break;
    case NODE_ADDRESS:
        strcpy(paramName,"NODE_ADDRESS");
        break;
    case NETWORK_LINE:
        strcpy(paramName,"NETWORK_LINE");
        break;
    case P1_MIN:
        strcpy(paramName,"P1_MIN");
        break;
    case P1_MAX:
        strcpy(paramName,"P1_MAX");
        break;
    case P2_MIN:
        strcpy(paramName,"P2_MIN");
        break;
    case P2_MAX:
        strcpy(paramName,"P2_MAX");
        break;
    case P3_MIN:
        strcpy(paramName,"P3_MIN");
        break;
    case P3_MAX:
        strcpy(paramName,"P3_MAX");
        break;
    case P4_MIN:
        strcpy(paramName,"P4_MIN");
        break;
    case P4_MAX:
        strcpy(paramName,"P4_MAX");
        break;
    case W1:
        strcpy(paramName,"W1");
        break;
    case W2:
        strcpy(paramName,"W2");
        break;
    case W3:
        strcpy(paramName,"W3");
        break;
    case W4:
        strcpy(paramName,"W4");
        break;
    case W5:
        strcpy(paramName,"W5");
        break;
    case TIDLE:
        strcpy(paramName,"TIDLE");
        break;
    case TINIL:
        strcpy(paramName,"TINIL");
        break;
    case TWUP:
        strcpy(paramName,"TWUP");
        break;
    case PARITY:
        strcpy(paramName,"PARITY");
        break;
    case BIT_SAMPLE_POINT:
        strcpy(paramName,"BIT_SAMPLE_POINT");
        break;
    case SYNC_JUMP_WIDTH:
        strcpy(paramName,"SYNC_JUMP_WIDTH");
        break;
    case W0:
        strcpy(paramName,"W0");
        break;
    case T1_MAX:
        strcpy(paramName,"T1_MAX");
        break;
    case T2_MAX:
        strcpy(paramName,"T2_MAX");
        break;
    case T4_MAX:
        strcpy(paramName,"T4_MAX");
        break;
    case T5_MAX:
        strcpy(paramName,"T5_MAX");
        break;
    case ISO15765_BS:
        strcpy(paramName,"ISO15765_BS");
        break;
    case ISO15765_STMIN:
        strcpy(paramName,"ISO15765_STMIN");
        break;
    case DATA_BITS:
        strcpy(paramName,"DATA_BITS");
        break;
    case FIVE_BAUD_MOD:
        strcpy(paramName,"FIVE_BAUD_MOD");
        break;
    case BS_TX:
        strcpy(paramName,"BS_TX");
        break;
    case STMIN_TX:
        strcpy(paramName,"STMIN_TX");
        break;
    case T3_MAX:
        strcpy(paramName,"T3_MAX");
        break;
    case ISO15765_WFT_MAX:
        strcpy(paramName,"ISO15765_WFT_MAX");
        break;
    case CAN_MIXED_FORMAT:
        strcpy(paramName,"CAN_MIXED_FORMAT");
        break;
    case J1962_PINS:
        strcpy(paramName,"J1962_PINS");
        break;
    case SW_CAN_HS_DATA_RATE:
        strcpy(paramName,"W_CAN_HS_DATA_RATE");
        break;
    case SW_CAN_SPEEDCHANGE_ENABLE:
        strcpy(paramName,"SW_CAN_SPEEDCHANGE_ENABLE");
        break;
    case SW_CAN_RES_SWITCH:
        strcpy(paramName,"SW_CAN_RES_SWITCH");
        break;
    case ACTIVE_CHANNELS:
        strcpy(paramName,"ACTIVE_CHANNELS");
        break;
    case SAMPLE_RATE:
        strcpy(paramName,"SAMPLE_RATE");
        break;
    case SAMPLES_PER_READING:
        strcpy(paramName,"SAMPLES_PER_READING");
        break;
    case READINGS_PER_MSG:
        strcpy(paramName,"READINGS_PER_MSG");
        break;
    case AVERAGING_METHOD:
        strcpy(paramName,"AVERAGING_METHOD");
        break;
    case SAMPLE_RESOLUTION:
        strcpy(paramName,"SAMPLE_RESOLUTION");
        break;
    case INPUT_RANGE_LOW:
        strcpy(paramName,"INPUT_RANGE_LOW");
        break;
    case INPUT_RANGE_HIGH:
        strcpy(paramName,"INPUT_RANGE_HIGH");
        break;
    default:
        sprintf(paramName,"%lu(unknown)",s.Parameter);
        break;
    }

    //DBGPRINT(("    %s : %u",paramName,s.Value));
    //emit LOG_D("    " << paramName << s.Value;
}


long J2534::PassThruIoctl(unsigned long ChannelID, unsigned long IoctlID, const void *pInput, void *pOutput)
{
    QByteArray output;
    QByteArray received;
    uint32_t par_cnt = 0;

    int input_as_sa = 0;
    int output_as_sa = 0;
    unsigned int i;
    SCONFIG_LIST* scl;
    long result = STATUS_NOERROR;
    char IoctlName[128];

    SCONFIG *cfgitem;
    //const SCONFIG_LIST *inputlist = pInput;

    switch (IoctlID)
    {
    case GET_CONFIG:
        strcpy(IoctlName,"GET_CONFIG");
        break;
    case SET_CONFIG:
        strcpy(IoctlName,"SET_CONFIG");
        break;
    case READ_VBATT:
        strcpy(IoctlName,"READ_VBATT");
        break;
    case FIVE_BAUD_INIT:
        strcpy(IoctlName,"FIVE_BAUD_INIT");
        input_as_sa = 1;
        output_as_sa = 1;
        break;
    case FAST_INIT:
        strcpy(IoctlName,"FAST_INIT");
        break;
    case CLEAR_TX_BUFFER:
        strcpy(IoctlName,"CLEAR_TX_BUFFER");
        break;
    case CLEAR_RX_BUFFER:
        strcpy(IoctlName,"CLEAR_RX_BUFFER");
        break;
    case CLEAR_PERIODIC_MSGS:
        strcpy(IoctlName,"CLEAR_PERIODIC_MSGS");
        break;
    case CLEAR_MSG_FILTERS:
        strcpy(IoctlName,"CLEAR_MSG_FILTERS");
        break;
    case CLEAR_FUNCT_MSG_LOOKUP_TABLE:
        strcpy(IoctlName,"CLEAR_FUNCT_MSG_LOOKUP_TABLE");
        break;
    case ADD_TO_FUNCT_MSG_LOOKUP_TABLE:
        strcpy(IoctlName,"ADD_TO_FUNCT_MSG_LOOKUP_TABLE");
        break;
    case DELETE_FROM_FUNCT_MSG_LOOKUP_TABLE:
        strcpy(IoctlName,"DELETE_FROM_FUNCT_MSG_LOOKUP_TABLE");
        break;
    case READ_PROG_VOLTAGE:
        strcpy(IoctlName,"READ_PROG_VOLTAGE");
        break;
//    case TX_IOCTL_APP_SERVICE:
//        strcpy(IoctlName,"APP_SERVICE");
//        break;
    default:
        sprintf(IoctlName,"%lu(unknown)",IoctlID);
        break;
    }

    if (IoctlID == GET_CONFIG)
    {

    }
    if (IoctlID == SET_CONFIG)
    {
        pOutput = NULL; // make some DLLs happy

        // dump params
        scl = (SCONFIG_LIST*)pInput;
        for (i = 0; i < scl->NumOfParams; i++)
            dump_sconfig_param((scl->ConfigPtr)[i]);

        //Enabling this could break some J2534 devices such as Denso DST-i
        /*for (i = 0; i < scl->NumOfParams; i++)
            if (!is_valid_sconfig_param((scl->ConfigPtr)[i]))
            {
                //emit LOG_D("param not allowed - not passing through and instead faking success" << result;
                return STATUS_NOERROR;
            }*/

        SCONFIG *cfgitem;
        par_cnt = scl->NumOfParams;
        for (i = 0; i < par_cnt; ++i)
        {
            cfgitem = &scl->ConfigPtr[i];
            output.clear();
            QString str = "ats" + QString::number(ChannelID) + " " + QString::number(cfgitem->Parameter) + " " + QString::number(cfgitem->Value) + "\r\n";
            output.append(str.toUtf8());
            write_serial_data(output);
            emit LOG_D("Sent: " + parseMessageToHex(output), true, true);
            received = read_serial_data(100, 50);
            emit LOG_D("Response: " + parseMessageToHex(received), true, true);
        }
    }
    if (IoctlID == READ_VBATT)
    {
        PASSTHRU_MSG rxmsg;
        unsigned long numRxMsg;
        QByteArray received;
        rxmsg.DataSize = 0;
        numRxMsg = 1;

        unsigned long *vBatt = (unsigned long*)pOutput;
        long pin = 16;
        output.clear();
        QString str = "atr " + QString::number((int)pin) + "\r\n";
        output.append(str.toUtf8());
        if (serial->bytesAvailable() || !rx_buf.isEmpty())
            return result;
        write_serial_data(output);
        emit LOG_D("Sent: " + parseMessageToHex(output), true, true);
        result = PassThruReadMsgs(ChannelID, &rxmsg, &numRxMsg, serial_read_timeout);
        if (result)
            return result;
        received.clear();
        for (unsigned long i = 0; i < rxmsg.DataSize; i++)
            received.append(rxmsg.Data[i]);
        emit LOG_D("Response: " + parseMessageToHex(received), true, true);
        QString response = QString(received).split(" ").at(QString(received).split(" ").length()-1);
        response = response.split("\r\n").at(0);
        //emit LOG_D("Pin 16 voltage: " + response + " mV", true, true);
        *vBatt = response.toULong();
    }

    if (IoctlID == FIVE_BAUD_INIT)
    {
        PASSTHRU_MSG rxmsg;
        unsigned long numRxMsg;
        QByteArray received;
        rxmsg.DataSize = 0;
        numRxMsg = 1;
        SBYTE_ARRAY *msg = (SBYTE_ARRAY*)pInput;
        SBYTE_ARRAY *response = (SBYTE_ARRAY*)pOutput;

        output.clear();
        QString str = "atw" + QString::number(ChannelID) + " " + QString::number(msg->BytePtr[0]) + " 0\r\n";
        output.append(str.toUtf8());
        write_serial_data(output);
        emit LOG_D("Sent: " + parseMessageToHex(output), true, true);
        memset(&rxmsg, 0, sizeof(rxmsg));
        result = PassThruReadMsgs(ChannelID, &rxmsg, &numRxMsg, serial_read_extra_long_timeout);
        if (result)
            return result;
        received.clear();
        for (unsigned long i = 0; i < rxmsg.DataSize; i++)
        {
            response->BytePtr[i] = rxmsg.Data[i];
            received.append(rxmsg.Data[i]);
        }
        response->NumOfBytes = rxmsg.DataSize;
        emit LOG_D("Response: " + parseMessageToHex(received), true, true);
    }

    if (IoctlID == FAST_INIT)
    {
        PASSTHRU_MSG *msg = (PASSTHRU_MSG*)pInput;

        output.clear();
        QString str = "aty" + QString::number(ChannelID) + " " + QString::number(msg->DataSize) + " 0\r\n";
        output.append(str.toUtf8());
        for (i = 0; i < msg->DataSize; i++)
            output.append(msg->Data[i]);
        write_serial_data(output);
        emit LOG_D("Sent: " + parseMessageToHex(output), true, true);
    }

    if (input_as_sa)
    {
        //emit LOG_D("Input", true, true);
        dump_sbyte_array((SBYTE_ARRAY*)pInput);
    }

    //result = (*pfPassThruIoctl)(ChannelID,IoctlID,pInput,pOutput);

    if (output_as_sa)
    {
        //emit LOG_D("Output", true, true);
        dump_sbyte_array((SBYTE_ARRAY*)pOutput);
    }

    return result;
}

void J2534::delay(int n)
{
    QTime dieTime = QTime::currentTime().addMSecs(n);
    while (QTime::currentTime() < dieTime)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 100);
}

void J2534::handle_error(QSerialPort::SerialPortError error)
{
    //emit LOG_D("Error:" << QString::number(error), true, true);

    if (error == QSerialPort::NoError)
    {
    }
    else if (error == QSerialPort::DeviceNotFoundError)
    {
        close_serial_port();
    }
    else if (error == QSerialPort::PermissionError)
    {
    }
    else if (error == QSerialPort::OpenError)
    {
        close_serial_port();
    }
    else if (error == QSerialPort::NotOpenError)
    {
        close_serial_port();
    }
    /*
    else if (error == QSerialPort::ParityError)
    {
    }
    else if (error == QSerialPort::FramingError)
    {
    }
    else if (error == QSerialPort::BreakConditionError)
    {
    }
*/
    else if (error == QSerialPort::WriteError)
    {
        close_serial_port();
    }
    else if (error == QSerialPort::ReadError)
    {
        close_serial_port();
    }
    else if (error == QSerialPort::ResourceError)
    {
        close_serial_port();
    }
    else if (error == QSerialPort::UnsupportedOperationError)
    {
    }
    else if (error == QSerialPort::TimeoutError)
    {
        close_serial_port();
        //emit LOG_D("Timeout error";
        /*
        if (serial->isOpen())
            serial->flush();
        else
            serial->close();
        */
    }
    else if (error == QSerialPort::UnknownError)
    {
        close_serial_port();
    }
}
