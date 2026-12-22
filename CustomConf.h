#ifndef CustomConfH
#define CustomConfH

#include <string>

namespace Json
{
    class Value;
}

struct CustomConf
{
    /** USB VID/PID, default: GE 28300 / 1878 "2-in-1 Phone" (Thomson Inc.) 0FD1:0004 */
    unsigned int vid;
    unsigned int pid;
    /** Status reported to handset in F8D7 (Skype user status code):
        0 = offline, 1 = online, 2 = SkypeMe, 3 = away, 4 = N/A, 5 = DND, 6 = invisible */
    unsigned int userStatus;
    /** Log every received / sent message (protocol debugging) */
    bool logPackets;
    /** Interval of status (F8D7) refresh [ms]; vendor application uses 2000 */
    unsigned int statusInterval;
    /** Set bit 0x02 in F8D7 status byte. Vendor application sets it ONLY in the message
        sent while it is shutting down, so it has to stay off for the handset to show
        "PC available". */
    bool statusBit1;
    /** Set bit 0x01 in F8D7 status byte = "Skype unavailable / logged out" in the vendor application. Keep off. */
    bool statusBit0;
    /** Send F8E8 (vendor application sends it in reply to the Skype version query) once after connecting */
    bool sendVersion;
    /** Notify handset (F8D1 + F8D3) about calls started in tSIP, not from the handset */
    bool notifyOutgoing;
    /** Use F8EC (vendor application) instead of F8D3 to tell handset that call dialed on it is connected */
    bool outgoingConnectEC;
    /** Handset signalling for incoming call: 0 = F8D1 only, 1 = F8D1 + F8E5 0x22, 2 = F8D1 (outgoing kind) + F8EC (default, rings the handset), 3 = F8D1 + F8EC */
    int incomingRingMode;
    /** Incoming call answered in tSIP window: tell handset call is connected (F8D3) instead of ended */
    bool answeredInTsipConnected;
    /** Call ended by remote side / caller gave up: 0 = F8D4 only (vendor application), 1 = F8D4 + F8D5 (previous behavior,
        handset showed "Net In Use" afterwards), 2 = F8D5 only */
    int remoteEndMode;
    /** Direct access to Unix /dev/hidrawN (for Wine, where the HID device path may be rejected by CreateFile):
        0 = off (use Windows HID API only), 1 = fallback (use it when the HID API cannot open the device),
        2 = use only this method */
    int unixHidraw;
    /** Unix hidraw node, e.g. "/dev/hidraw0"; empty = find it by VID/PID in /sys/class/hidraw */
    std::string unixHidrawDevice;
    /** Delay [ms] between dialing on handset and sending "connected" to handset (tSIP v1 interface cannot report remote answer) */
    unsigned int outgoingConnectDelay;
    /** If 0..255: send this raw value as F8D7 payload instead of the computed one (experiments). -1 = off */
    int statusOverride;

    CustomConf(void);
    void toJson(Json::Value &jv) const;
    void fromJson(const Json::Value &jv);
};

extern CustomConf customConf;

#endif // CustomConfH
