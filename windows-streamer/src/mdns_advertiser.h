#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

namespace wivrn_win
{

/// Minimal zero-dependency WinSock2 mDNS responder advertising `_wivrn._tcp.local.`
/// on 224.0.0.251:5353 so stock Steam Frame / Linux / Android WiVRn clients
/// automatically discover this Windows SteamVR streamer in their lobby.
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
	void thread_main();
	void send_announcement(uintptr_t sock);
	uint32_t detect_lan_ipv4() const;

	std::atomic<bool> running_{false};
	std::thread thread_;
	uint16_t port_ = 9757;
	uint64_t protocol_version_ = 0;
	std::string hostname_;
	std::string instance_name_;
	std::string cookie_;
};

} // namespace wivrn_win
