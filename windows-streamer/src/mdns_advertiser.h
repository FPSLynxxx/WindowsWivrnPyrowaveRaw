#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace wivrn_win
{

/// Minimal zero-dependency WinSock2 mDNS responder advertising `_wivrn._tcp.local.`
/// on 224.0.0.251:5353 across ALL active IPv4 interfaces (Ethernet, Wi-Fi, and
/// Steam Frame 6 GHz Wireless Adapter / direct USB-WiFi dongle) so stock WiVRn
/// clients automatically discover the fastest direct link.
class MdnsAdvertiser
{
public:
	MdnsAdvertiser() = default;
	~MdnsAdvertiser();

	MdnsAdvertiser(const MdnsAdvertiser &) = delete;
	MdnsAdvertiser & operator=(const MdnsAdvertiser &) = delete;

	bool start(uint16_t service_port, uint64_t protocol_version, const std::string & service_name = "");
	void stop();

private:
	struct AdapterIp
	{
		uint32_t ipv4_net = 0;
		bool is_wireless_or_usb = false;
	};

	void thread_main();
	void send_announcement(uintptr_t sock);
	std::vector<AdapterIp> detect_all_ipv4() const;

	std::atomic<bool> running_{false};
	std::thread thread_;
	uint16_t port_ = 9757;
	uint64_t protocol_version_ = 0;
	std::string hostname_;
	std::string instance_name_;
	std::string cookie_;
};

} // namespace wivrn_win
