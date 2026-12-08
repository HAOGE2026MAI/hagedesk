#ifndef _HAGEDESK_WOL_SENDER_H_
#define _HAGEDESK_WOL_SENDER_H_

#include <string>
#include <vector>

namespace hagedesk {

// Sends a standard IEEE 802.3 Wake-on-LAN Magic Packet (6x0xFF + 16xMAC)
// over UDP broadcast to port 9. Returns true if at least one packet was sent.
bool SendWakeOnLanMagicPacket(const std::string& mac_address);
int SendWakeOnLanBatch(const std::vector<std::string>& mac_addresses);

}  // namespace hagedesk

#endif
