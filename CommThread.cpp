/** \file
    \brief Communication with Giant Telecom USB DECT "Skype" phones
    (GE 28300 / GE 1878 / Thomson "2-in-1 Phone", USB 0FD1:0004).

    Protocol reconstructed by static analysis of the vendor application
    "SKYLINK 2-in-1 Phone Utility.exe" v2.0.0.11 (Giant Telecom Ltd., 2006);
    see README.md for details. Not verified with real hardware yet.

    Transport: HID, 16-byte input/output reports (+ report ID 0).
    A message is a byte stream split into ceil(len/16) consecutive reports:
        [0..1] opcode, little endian, 0xF8xx
        [2..3] total message length (header included), little endian, max 200
        [4..]  payload
    Most call-related messages carry a call ID (1..0x40) in payload[0].
*/

#include "CommThread.h"
#include "..\tSIP\tSIP\phone\Phone.h"
#include "HidDevice.h"
#include "Log.h"
#include "CustomConf.h"
#include "Mutex.h"
#include "ScopedLock.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <string>
#include <vector>

void Key(int keyCode, int state);

using namespace nsHidDevice;

namespace {

enum { PKT_LEN = 16 };
enum { MAX_MSG_LEN = 200 };
enum { MAX_NAME_LEN = 17 };     ///< vendor app truncates caller name to 17 characters

/** Device -> PC */
enum {
    DEV_DIAL            = 0xF8C3,   ///< [id][kind: 0x17 = voicemail][n][digits...]; n = 0: redial
    DEV_ANSWER          = 0xF8C4,   ///< [id] incoming call answered on handset
    DEV_C5              = 0xF8C5,   ///< [id] (used with voicemail playback)
    DEV_HANGUP          = 0xF8C6,   ///< [id or 0xF0 = all]
    DEV_C7              = 0xF8C7,
    DEV_DTMF            = 0xF8C8,   ///< [id][n][digits...]
    DEV_LIST            = 0xF8E3,   ///< contact list related
    DEV_HOLD            = 0xF8E4,   ///< hold / resume
    DEV_QUERY_REPLY     = 0xF8E5,   ///< reply to PC_QUERY
    DEV_PHONEBOOK       = 0xF8E6,
    DEV_E8              = 0xF8E8,
    DEV_EB              = 0xF8EB,
    DEV_OPEN_CONFIRM    = 0xF8ED
};

/** PC -> device */
enum {
    PC_CALLER_INFO      = 0xF8D1,   ///< [id][0x16 incoming / 0x10 outgoing][n][name...]
    PC_CALL_PROCEEDING  = 0xF8D2,   ///< [id] (sent after PC_CALL_ACCEPTED for handset-originated call)
    PC_CALL_CONNECTED   = 0xF8D3,   ///< [id] vendor app: sent when incoming call was answered on handset (after F8C4)
    PC_CALL_CONNECTED_OUT = 0xF8EC, ///< [id] vendor app: sent when call dialed on handset (F8C3 + F8C5) is answered (Skype INPROGRESS)
    PC_CALL_END         = 0xF8D4,   ///< [id] call ended by PC/remote side
    PC_CALL_RELEASE     = 0xF8D5,   ///< [id] release call ID (also as ack of DEV_HANGUP)
    PC_STATUS           = 0xF8D7,   ///< [status << 4 | 0x01 (Skype NOT available / logged out)]; bit 0x02 is set by the vendor app ONLY when it exits
    PC_SKYPE_VERSION    = 0xF8E8,   ///< header only (length 4); vendor app sends it after Skype version reply
    PC_CALL_ACCEPTED    = 0xF8E1,   ///< [id] call dialed on handset accepted
    PC_QUERY            = 0xF8E5,
    PC_TIME             = 0xF8EA    ///< [year-1900][month 1..12][day][hour][min][sec]
};

volatile bool connected = false;
volatile bool exited = false;

Mutex mutexState;
int callState = 0;
int ringState = 0;
std::string callDisplay;

struct SharedState {
    int callState;
    int ringState;
    std::string display;
};

SharedState GetSharedState(void) {
    ScopedLock<Mutex> lock(mutexState);
    SharedState s;
    s.callState = callState;
    s.ringState = ringState;
    s.display = callDisplay;
    return s;
}

std::string HexDump(const unsigned char *buf, int len) {
    std::string s;
    char tmp[4];
    for (int i=0; i<len; i++) {
        snprintf(tmp, sizeof(tmp), "%02X ", buf[i]);
        s += tmp;
    }
    return s;
}

bool CharToKey(char c, int &key) {
    if (c >= '0' && c <= '9') {
        key = KEY_0 + (c - '0');
    } else if (c == '*') {
        key = KEY_STAR;
    } else if (c == '#') {
        key = KEY_HASH;
    } else {
        return false;
    }
    return true;
}

void PressKey(int key) {
    Key(key, 1);
    Key(key, 0);
}

void PressDigits(const std::string &digits) {
    for (unsigned int i=0; i<digits.size(); i++) {
        int key;
        if (CharToKey(digits[i], key))
            PressKey(key);
    }
}


class GiantPhone {
public:
    GiantPhone(HidDevice &dev, int inReportLen, int outReportLen):
        dev(dev),
        inReportLen(inReportLen),
        outReportLen(outReportLen),
        rxExpected(0),
        lastStatusTick(0),
        lastTimeUpdate(0),
        nextCallId(0),
        state(IDLE),
        stateTick(0),
        callId(0),
        prevCallState(0),
        prevRingState(0)
    {}

    int Init(void);
    /** \return 0 on success, non-zero on I/O error */
    int Poll(void);

private:
    enum CallState {
        IDLE = 0,
        OUTGOING,       ///< dialed on handset, passed to tSIP
        INCOMING,       ///< handset ringing
        CONNECTED
    };

    HidDevice &dev;
    int inReportLen;
    int outReportLen;

    std::vector<unsigned char> rxBuf;
    unsigned int rxExpected;

    DWORD lastStatusTick;
    time_t lastTimeUpdate;
    unsigned char nextCallId;

    CallState state;
    DWORD stateTick;
    unsigned char callId;
    int prevCallState;
    int prevRingState;
    std::string selectedNumber;     ///< number reported by handset in F8E3 (used by following F8C3 with empty number)

    void SetState(CallState s) {
        if (s != state)
            LOG("Giant: call state %d -> %d (call ID 0x%02X)", state, s, callId);
        state = s;
        stateTick = GetTickCount();
    }

    unsigned char AllocCallId(void) {
        nextCallId++;
        if (nextCallId > 0x40)
            nextCallId = 1;
        return nextCallId;
    }

    int Send(unsigned int opcode, const unsigned char *payload, unsigned int len);
    int Send(unsigned int opcode, unsigned char b) {
        return Send(opcode, &b, 1);
    }
    int Receive(std::vector<unsigned char> &msg, bool &complete);

    int SendStatus(void);
    int SendTime(void);
    int SendCallerInfo(unsigned char id, bool incoming, const std::string &name);
    int EndCall(void);

    int HandleMessage(const std::vector<unsigned char> &msg);
    int HandleTsipState(void);
};

int GiantPhone::Send(unsigned int opcode, const unsigned char *payload, unsigned int len) {
    std::vector<unsigned char> msg(4 + len);
    unsigned int total = msg.size();
    msg[0] = opcode & 0xFF;
    msg[1] = (opcode >> 8) & 0xFF;
    msg[2] = total & 0xFF;
    msg[3] = (total >> 8) & 0xFF;
    if (len)
        memcpy(&msg[4], payload, len);
    if (customConf.logPackets) {
        LOG("Giant TX: %s", HexDump(&msg[0], msg.size()).c_str());
    }

    int reportLen = outReportLen - 1;   // excluding report ID
    if (reportLen < PKT_LEN)
        reportLen = PKT_LEN;
    for (unsigned int offset = 0; offset < total; offset += PKT_LEN) {
        unsigned char report[64];
        memset(report, 0, sizeof(report));
        unsigned int chunk = total - offset;
        if (chunk > PKT_LEN)
            chunk = PKT_LEN;
        memcpy(report, &msg[offset], chunk);
        int status = dev.WriteReport(HidDevice::E_REPORT_OUT, 0, report, reportLen);
        if (status != 0) {
            LOG("Giant: error writing report: %s", HidDevice::GetErrorDesc(status).c_str());
            return status;
        }
    }
    return 0;
}

int GiantPhone::Receive(std::vector<unsigned char> &msg, bool &complete) {
    complete = false;
    unsigned char buf[64];
    memset(buf, 0, sizeof(buf));
    int size = inReportLen - 1;
    if (size > (int)sizeof(buf) - 1)
        size = sizeof(buf) - 1;
    int status = dev.ReadReport(HidDevice::E_REPORT_IN, 0, (char*)buf, &size, 50);
    if (status == HidDevice::E_ERR_TIMEOUT)
        return 0;
    if (status != 0) {
        LOG("Giant: error reading report: %s", HidDevice::GetErrorDesc(status).c_str());
        return status;
    }

    if (rxExpected == 0) {
        // first report of a message
        unsigned int len = buf[2] | (buf[3] << 8);
        if (buf[1] != 0xF8 || len < 4 || len > MAX_MSG_LEN) {
            LOG("Giant: unexpected report, ignoring: %s", HexDump(buf, PKT_LEN).c_str());
            return 0;
        }
        rxExpected = len;
        rxBuf.clear();
    }
    unsigned int chunk = rxExpected - rxBuf.size();
    if (chunk > PKT_LEN)
        chunk = PKT_LEN;
    rxBuf.insert(rxBuf.end(), buf, buf + chunk);
    if (rxBuf.size() >= rxExpected) {
        msg = rxBuf;
        rxExpected = 0;
        rxBuf.clear();
        complete = true;
        if (customConf.logPackets) {
            LOG("Giant RX: %s", HexDump(&msg[0], msg.size()).c_str());
        }
    }
    return 0;
}

int GiantPhone::SendStatus(void) {
    lastStatusTick = GetTickCount();
    /* Vendor application (SKYLINK 2-in-1 Phone Utility.exe 2.0.0.11):
        - periodic F8D7 (timer 2000 ms): bits 7..4 = user status (ONLINE = 1 ...),
          bit 0x01 = Skype NOT available (set for "Skype API not available", "connecting refused",
          "pending authorization" and LOGGEDOUT, cleared for ONLINE/AWAY/DND...), bit 0x02 cleared
        - F8D7 sent from the shutdown routine: bit 0x02 SET
       so for a working "PC available, online" state the byte is 0x10. */
    unsigned char status = (customConf.userStatus & 0x0F) << 4;
    if (customConf.statusBit0)
        status |= 0x01;
    if (customConf.statusBit1)
        status |= 0x02;
    if (customConf.statusOverride >= 0)
        status = static_cast<unsigned char>(customConf.statusOverride);
    return Send(PC_STATUS, status);
}

int GiantPhone::SendTime(void) {
    time(&lastTimeUpdate);
    struct tm *t = localtime(&lastTimeUpdate);
    unsigned char buf[6];
    buf[0] = t->tm_year;
    buf[1] = t->tm_mon + 1;
    buf[2] = t->tm_mday;
    buf[3] = t->tm_hour;
    buf[4] = t->tm_min;
    buf[5] = t->tm_sec;
    return Send(PC_TIME, buf, sizeof(buf));
}

int GiantPhone::SendCallerInfo(unsigned char id, bool incoming, const std::string &name) {
    std::string n = name.empty() ? std::string("Unknown Number") : name;
    if (n.size() > MAX_NAME_LEN)
        n = n.substr(0, MAX_NAME_LEN);
    std::vector<unsigned char> buf;
    buf.push_back(id);
    buf.push_back(incoming ? 0x16 : 0x10);
    buf.push_back(static_cast<unsigned char>(n.size()));
    buf.insert(buf.end(), n.begin(), n.end());
    return Send(PC_CALLER_INFO, &buf[0], buf.size());
}

int GiantPhone::EndCall(void) {
    if (state == IDLE)
        return 0;
    LOG("Giant: ending call 0x%02X from PC side", callId);
    int status = 0;
    /* Vendor application sends only F8D4 when the remote side ends a call (F8D5 is the reply to F8C6 from handset).
       Sending F8D4 + F8D5 back-to-back (call dialed on the handset, missed incoming call) left the handset in
       "Net In Use" until it was reconnected. */
    int mode = customConf.remoteEndMode;
    if (mode == 0 || mode == 1)
        status = Send(PC_CALL_END, callId);
    if (status == 0 && (mode == 1 || mode == 2))
        status = Send(PC_CALL_RELEASE, callId);
    SetState(IDLE);
    return status;
}

int GiantPhone::Init(void) {
    int status = SendStatus();
    if (status == 0 && customConf.sendVersion)
        status = Send(PC_SKYPE_VERSION, NULL, 0);
    if (status == 0)
        status = SendTime();
    return status;
}

int GiantPhone::HandleMessage(const std::vector<unsigned char> &msg) {
    unsigned int opcode = msg[0] | (msg[1] << 8);
    const unsigned char *p = msg.size() > 4 ? &msg[4] : NULL;
    unsigned int plen = msg.size() - 4;
    int status = 0;

    switch (opcode) {
    case DEV_DIAL: {
        if (plen < 3)
            break;
        unsigned char id = p[0];
        unsigned char kind = p[1];
        unsigned int n = p[2];
        if (n > plen - 3)
            n = plen - 3;
        std::string number(p + 3, p + 3 + n);
        LOG("Giant: dial from handset, call ID 0x%02X, kind 0x%02X, number [%s]", id, kind, number.c_str());
        if (state != IDLE) {
            LOG("Giant: dial while call active, ignoring");
            break;
        }
        callId = id;
        if (kind == 0x17) {
            LOG("Giant: voicemail is not supported");
            status = Send(PC_CALL_END, id);
            if (status == 0)
                status = Send(PC_CALL_RELEASE, id);
            break;
        }
        if (number.empty() && !selectedNumber.empty()) {
            // vendor application dials the number received earlier in F8E3 when F8C3 carries no digits
            number = selectedNumber;
            LOG("Giant: using number selected on handset [%s]", number.c_str());
        } else if (number.empty()) {
            LOG("Giant: redial requested");     // tSIP: "call" key with empty number = redial
        }
        selectedNumber.clear();
        PressDigits(number);
        PressKey(KEY_CALL_MAKE_ANSWER);
        SetState(OUTGOING);
        status = Send(PC_CALL_ACCEPTED, id);
        if (status == 0)
            status = Send(PC_CALL_PROCEEDING, id);
        if (status == 0)
            status = SendCallerInfo(id, false, number);
        break;
    }
    case DEV_ANSWER:
        if (plen >= 1)
            LOG("Giant: answer from handset, call ID 0x%02X", p[0]);
        if (state == INCOMING) {
            PressKey(KEY_CALL_MAKE_ANSWER);
            SetState(CONNECTED);
            status = Send(PC_CALL_CONNECTED, callId);
        }
        break;
    case DEV_HANGUP: {
        unsigned char id = plen >= 1 ? p[0] : 0xF0;
        LOG("Giant: hangup from handset, call ID 0x%02X", id);
        if (state != IDLE && (id == 0xF0 || id == callId)) {
            PressKey(KEY_CALL_HANGUP);
            status = Send(PC_CALL_RELEASE, callId);
            SetState(IDLE);
        } else if (id != 0xF0) {
            status = Send(PC_CALL_RELEASE, id);
        }
        break;
    }
    case DEV_DTMF: {
        if (plen < 2)
            break;
        unsigned int n = p[1];
        if (n > plen - 2)
            n = plen - 2;
        std::string digits(p + 2, p + 2 + n);
        LOG("Giant: DTMF from handset [%s]", digits.c_str());
        PressDigits(digits);
        break;
    }
    case DEV_LIST: {
        // [type][n][m][number: n bytes][name: m bytes]; type 0/2 = number selected / entered on handset
        if (plen < 3)
            break;
        unsigned int type = p[0];
        unsigned int n = p[1];
        if (n > plen - 3)
            n = plen - 3;
        std::string number(p + 3, p + 3 + n);
        LOG("Giant: handset number info, type %u, number [%s]", type, number.c_str());
        if (type == 0 || type == 2)
            selectedNumber = number;
        break;
    }
    case DEV_OPEN_CONFIRM:
        LOG("Giant: open confirm");
        break;
    case DEV_HOLD:
        LOG("Giant: hold/resume request (not supported)");
        break;
    case DEV_C5:
    case DEV_C7:
    case DEV_QUERY_REPLY:
    case DEV_PHONEBOOK:
    case DEV_E8:
    case DEV_EB:
    case 0xF8E9:    // sent by handset right after connecting, ignored by vendor application
        break;
    default:
        LOG("Giant: unknown opcode 0x%04X", opcode);
        break;
    }
    return status;
}

int GiantPhone::HandleTsipState(void) {
    int status = 0;
    SharedState s = GetSharedState();

    if (s.ringState && !prevRingState && state == IDLE) {
        callId = AllocCallId();
        LOG("Giant: incoming call from [%s], call ID 0x%02X", s.display.c_str(), callId);
        /* Vendor application sends only F8D1 (0x16) for incoming call, but the tested handset (GE 28300) then shows
           the number without ringing. customConf.incomingRingMode:
           0 - F8D1 (0x16) only (vendor application behavior); 1 - F8D1 (0x16) + F8E5 0x22 (handset did not ring);
           2 - F8D1 (0x10) + F8EC (default; the sequence makes the handset ring, tested); 3 - F8D1 (0x16) + F8EC (untested) */
        int mode = customConf.incomingRingMode;
        status = SendCallerInfo(callId, mode != 2, s.display);
        if (status == 0 && mode == 1)
            status = Send(PC_QUERY, static_cast<unsigned char>(0x22));
        if (status == 0 && (mode == 2 || mode == 3))
            status = Send(PC_CALL_CONNECTED_OUT, callId);
        SetState(INCOMING);
    } else if (state == INCOMING && prevRingState && !s.ringState) {
        if (s.callState && customConf.answeredInTsipConnected) {
            // ringing stopped but call is still there: answered in tSIP window
            LOG("Giant: call 0x%02X answered in tSIP", callId);
            SetState(CONNECTED);
            status = Send(PC_CALL_CONNECTED, callId);
        } else {
            // ringing stopped without answering on handset: caller gave up or call rejected - stop ringing handset
            status = EndCall();
        }
    } else if (state == OUTGOING) {
        if (s.callState && GetTickCount() - stateTick >= customConf.outgoingConnectDelay) {
            // plugin interface v1 does not report remote answer - treat call as connected once it exists
            SetState(CONNECTED);
            if (customConf.outgoingConnectEC)
                status = Send(PC_CALL_CONNECTED_OUT, callId);
            else
                status = Send(PC_CALL_CONNECTED, callId);
        } else if (!s.callState && GetTickCount() - stateTick > 5000) {
            LOG("Giant: tSIP did not start call dialed on handset");
            status = EndCall();
        }
    } else if (state == CONNECTED && prevCallState && !s.callState) {
        status = EndCall();
    } else if (state == IDLE && s.callState && !prevCallState && !s.ringState && customConf.notifyOutgoing) {
        // call started in tSIP (not from handset): tell handset about it (best effort, protocol guessed)
        callId = AllocCallId();
        LOG("Giant: outgoing call started in tSIP [%s], call ID 0x%02X", s.display.c_str(), callId);
        status = SendCallerInfo(callId, false, s.display);
        if (status == 0)
            status = Send(customConf.outgoingConnectEC ? PC_CALL_CONNECTED_OUT : PC_CALL_CONNECTED, callId);
        SetState(CONNECTED);
    }

    prevCallState = s.callState;
    prevRingState = s.ringState;
    return status;
}

int GiantPhone::Poll(void) {
    std::vector<unsigned char> msg;
    bool complete;
    int status = Receive(msg, complete);
    if (status)
        return status;
    if (complete) {
        status = HandleMessage(msg);
        if (status)
            return status;
    }

    if (GetTickCount() - lastStatusTick > customConf.statusInterval) {
        status = SendStatus();
        if (status)
            return status;
    }
    if (difftime(time(NULL), lastTimeUpdate) > 5*60) {
        status = SendTime();
        if (status)
            return status;
    }
    return HandleTsipState();
}

}   // namespace


DWORD WINAPI CommThreadProc(LPVOID data) {
    HidDevice hidDevice;
    unsigned int loopCnt = 0;
    std::string lastDiag;

    LOG("Running Giant Telecom phone comm thread, VID:PID = %04X:%04X", customConf.vid, customConf.pid);

    while (connected) {
        if (loopCnt % 40 == 0) {
            int status = HidDevice::E_ERR_NOTFOUND;
            if (customConf.unixHidraw != 2)
                status = hidDevice.Open(customConf.vid, customConf.pid, NULL, NULL, PKT_LEN + 1);
            else
                hidDevice.ClearDiagnostics();
            if (status != 0 && customConf.unixHidraw >= 1)
                status = hidDevice.OpenUnixHidraw(customConf.vid, customConf.pid, customConf.unixHidrawDevice, PKT_LEN + 1);
            if (status == 0) {
                int inLen = 0, outLen = 0, featLen = 0;
                hidDevice.GetReportLengths(inLen, outLen, featLen);
                LOG("Giant phone connected (%s), report lengths: in %d, out %d, feature %d",
                    hidDevice.GetPath().c_str(), inLen, outLen, featLen);
                if (outLen < PKT_LEN + 1) {
                    LOG("Giant: unexpected output report length, device not supported");
                } else {
                    GiantPhone phone(hidDevice, inLen, outLen);
                    if (phone.Init() == 0) {
                        while (connected) {
                            if (phone.Poll() != 0)
                                break;
                        }
                    }
                }
                hidDevice.Close();
                LOG("Giant phone disconnected");
            } else {
                // log enumeration details whenever they change (e.g. Wine/winebus does not expose the device)
                std::string diag = hidDevice.GetDiagnostics();
                if (diag != lastDiag) {
                    lastDiag = diag;
                    LOG("Giant: HID enumeration:\n%s", diag.c_str());
                }
                if (loopCnt % 400 == 0)
                    LOG("Error opening Giant Telecom phone: %s", HidDevice::GetErrorDesc(status).c_str());
            }
        }
        loopCnt++;
        Sleep(50);
    }

    hidDevice.Close();
    exited = true;
    return 0;
}


int CommThreadStart(void) {
    DWORD dwtid;
    exited = false;
    connected = true;
    HANDLE CommThread = CreateThread(NULL, 0, CommThreadProc, NULL, 0, &dwtid);
    if (CommThread == NULL) {
        connected = false;
        exited = true;
    } else {
        CloseHandle(CommThread);
    }
    return 0;
}

int CommThreadStop(void) {
    connected = false;
    while (!exited) {
        Sleep(50);
    }
    return 0;
}

void UpdateRegistrationState(int state) {
}

void UpdateCallState(int state, const char* display) {
    ScopedLock<Mutex> lock(mutexState);
    callState = state;
    callDisplay = display ? display : "";
}

void UpdateRing(int state) {
    ScopedLock<Mutex> lock(mutexState);
    ringState = state;
}
