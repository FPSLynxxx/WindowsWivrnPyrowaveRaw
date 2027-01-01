#include "mdns_advertiser.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <vector>

namespace wivrn_win
{

namespace
{

void append_u16_be(std::vector<uint8_t> & buf, uint16_t v)
{
	buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_u32_be(std::vector<uint8_t> & buf, uint32_t v)
{
	buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
	buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
	buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
	buf.push_back(static_cast<uint8_t>(v & 0xFF));
}

void append_dns_name(std::vector<uint8_t> & buf, const std::string & fqdn)
{
	size_t start = 0;
	while (start < fqdn.size())
	{
		size_t dot = fqdn.find('.', start);
		if (dot == std::string::npos)
			dot = fqdn.size();
		size_t len = dot - start;
		if (len > 0 && len < 64)
		{
			buf.push_back(static_cast<uint8_t>(len));
			for (size_t i = start; i < dot; ++i)
				buf.push_back(static_cast<uint8_t>(fqdn[i]));
		}
		start = dot + 1;
	}
	buf.push_back(0);
}

void append_rr_header(std::vector<uint8_t> & buf, const std::string & name, uint16_t type, uint16_t cls, uint32_t ttl, const std::vector<uint8_t> & rdata)
{
	append_dns_name(buf, name);
	append_u16_be(buf, type);
	append_u16_be(buf, cls);
	append_u32_be(buf, ttl);
	append_u16_be(buf, static_cast<uint16_t>(rdata.size()));
	buf.insert(buf.end(), rdata.begin(), rdata.end());
}

} // namespace

MdnsAdvertiser::~MdnsAdvertiser()
{
	stop();
}

bool MdnsAdvertiser::start(uint16_t service_port, uint64_t protocol_version, const std::string & service_name)
{
	if (running_.load())
		return true;

	port_ = service_port;
	protocol_version_ = protocol_version;

	char host_buf[128]{};
	if (gethostname(host_buf, sizeof(host_buf) - 1) == 0 && host_buf[0] != '\0')
		hostname_ = host_buf;
	else
		hostname_ = "WindowsPC";

	instance_name_ = service_name.empty() ? (hostname_ + " (PyroWave)") : service_name;

	// Stable deterministic cookie from hostname
	uint64_t h1 = 0xcbf29ce484222325ULL;
	for (char c: hostname_)
		h1 = (h1 ^ static_cast<uint8_t>(c)) * 0x100000001b3ULL;
	char cbuf[33]{};
	std::snprintf(cbuf, sizeof(cbuf), "%016llx%016llx",
	              static_cast<unsigned long long>(h1),
	              static_cast<unsigned long long>(h1 ^ 0x574956524e57494eULL));
	cookie_ = cbuf;

	running_ = true;
	thread_ = std::thread(&MdnsAdvertiser::thread_main, this);
	return true;
}

void MdnsAdvertiser::stop()
{
	running_ = false;
	if (thread_.joinable())
		thread_.join();
}

std::vector<MdnsAdvertiser::AdapterIp> MdnsAdvertiser::detect_all_ipv4() const
{
	std::vector<AdapterIp> result;
	ULONG buf_len = 32768;
	std::vector<uint8_t> buf(buf_len);
	auto * addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
	ULONG ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, addrs, &buf_len);
	if (ret == ERROR_BUFFER_OVERFLOW)
	{
		buf.resize(buf_len);
		addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
		ret = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, addrs, &buf_len);
	}
	if (ret != NO_ERROR)
		return result;

	for (auto * a = addrs; a != nullptr; a = a->Next)
	{
		if (a->OperStatus != IfOperStatusUp ||
		    a->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
		    a->IfType == IF_TYPE_TUNNEL)
			continue;

		// Detect Steam Frame 6 GHz dongle / Wi-Fi / USB direct adapters so we prioritize them first
		bool is_direct = (a->IfType == IF_TYPE_IEEE80211);
		if (a->Description)
		{
			std::wstring desc(a->Description);
			if (desc.find(L"Hyper-V") != std::wstring::npos ||
			    desc.find(L"vEthernet") != std::wstring::npos ||
			    desc.find(L"WSL") != std::wstring::npos ||
			    desc.find(L"VirtualBox") != std::wstring::npos ||
			    desc.find(L"VMware") != std::wstring::npos ||
			    desc.find(L"WireGuard") != std::wstring::npos ||
			    desc.find(L"Tailscale") != std::wstring::npos ||
			    desc.find(L"ZeroTier") != std::wstring::npos)
				continue;
			if (desc.find(L"Valve") != std::wstring::npos ||
			    desc.find(L"Frame") != std::wstring::npos ||
			    desc.find(L"Steam") != std::wstring::npos ||
			    desc.find(L"6E") != std::wstring::npos ||
			    desc.find(L"Wi-Fi") != std::wstring::npos ||
			    desc.find(L"Wireless") != std::wstring::npos ||
			    desc.find(L"USB") != std::wstring::npos)
				is_direct = true;
		}

		for (auto * u = a->FirstUnicastAddress; u != nullptr; u = u->Next)
		{
			if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
				continue;
			auto * sin = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr);
			const uint32_t ip_net = sin->sin_addr.s_addr;
			const uint32_t ip_h = ntohl(ip_net);
			// Include RFC1918 private LAN (192.168.x.x, 10.x.x.x, 172.16-31.x.x) AND link-local (169.254.x.x for direct dongles)
			const bool is_private = ((ip_h >> 16) == 0xC0A8) || ((ip_h >> 24) == 10) || ((ip_h >> 20) == 0xAC1) || ((ip_h >> 16) == 0xA9FE);
			if (!is_private)
				continue;

			bool dup = false;
			for (const auto & ex: result)
				if (ex.ipv4_net == ip_net)
					dup = true;
			if (!dup)
				result.push_back(AdapterIp{ip_net, is_direct});
		}
	}

	// Put direct wireless / 6 GHz dongle adapters first
	std::stable_sort(result.begin(), result.end(), [](const AdapterIp & a, const AdapterIp & b) {
		return a.is_wireless_or_usb && !b.is_wireless_or_usb;
	});
	return result;
}

void MdnsAdvertiser::send_announcement(uintptr_t sock_val)
{
	SOCKET s = static_cast<SOCKET>(sock_val);
	if (s == INVALID_SOCKET)
		return;

	const auto adapters = detect_all_ipv4();
	if (adapters.empty())
		return;

	const std::string service_type = "_wivrn._tcp.local";
	char proto_txt[48]{};
	std::snprintf(proto_txt, sizeof(proto_txt), "protocol=%016llx", static_cast<unsigned long long>(protocol_version_));
	const std::string ver_txt = "version=pyrowave-win";

	sockaddr_in mcast{};
	mcast.sin_family = AF_INET;
	mcast.sin_port = htons(5353);
	inet_pton(AF_INET, "224.0.0.251", &mcast.sin_addr);

	size_t direct_count = 0, lan_count = 0;
	for (const auto & a: adapters)
		(a.is_wireless_or_usb ? direct_count : lan_count)++;

	for (size_t idx = 0; idx < adapters.size(); ++idx)
	{
		const uint32_t ipv4_net = adapters[idx].ipv4_net;
		const uint32_t ip_h = ntohl(ipv4_net);
		const unsigned b3 = (ip_h >> 8) & 0xFFu;
		const unsigned b4 = ip_h & 0xFFu;

		// Distinct host & instance per NIC so Avahi on Steam Frame never overwrites the 6 GHz dongle IP with Ethernet
		char host_buf[192]{};
		std::snprintf(host_buf, sizeof(host_buf), "%s-%u-%u.local", hostname_.c_str(), b3, b4);
		const std::string host_local = host_buf;

		std::string inst = instance_name_;
		if (adapters.size() > 1)
		{
			char tag[48]{};
			if (adapters[idx].is_wireless_or_usb)
			{
				if (direct_count > 1)
					std::snprintf(tag, sizeof(tag), " [Direct .%u.%u]", b3, b4);
				else
					std::snprintf(tag, sizeof(tag), " [Direct]");
			}
			else
			{
				if (lan_count > 1)
					std::snprintf(tag, sizeof(tag), " [LAN .%u.%u]", b3, b4);
				else
					std::snprintf(tag, sizeof(tag), " [LAN]");
			}
			inst += tag;
		}
		const std::string full_service = inst + "." + service_type;

		// Distinct deterministic cookie per interface so both entries can coexist cleanly in WiVRn lobby
		char ck_buf[40]{};
		std::snprintf(ck_buf, sizeof(ck_buf), "cookie=%.28s%02x%02x", cookie_.c_str(), b3, b4);

		std::vector<uint8_t> pkt;
		pkt.reserve(512);
		append_u16_be(pkt, 0);      // ID = 0
		append_u16_be(pkt, 0x8400); // QR=1, AA=1 (authoritative response)
		append_u16_be(pkt, 0);      // QDCOUNT
		append_u16_be(pkt, 4);      // ANCOUNT (PTR, SRV, TXT, A)
		append_u16_be(pkt, 0);      // NSCOUNT
		append_u16_be(pkt, 0);      // ARCOUNT

		// 1. PTR: _wivrn._tcp.local -> <instance>._wivrn._tcp.local
		std::vector<uint8_t> ptr_rdata;
		append_dns_name(ptr_rdata, full_service);
		append_rr_header(pkt, service_type, 12, 0x0001, 120, ptr_rdata);

		// 2. SRV: <instance>._wivrn._tcp.local -> port, <host>.local
		std::vector<uint8_t> srv_rdata;
		append_u16_be(srv_rdata, 0);     // priority
		append_u16_be(srv_rdata, 0);     // weight
		append_u16_be(srv_rdata, port_); // port
		append_dns_name(srv_rdata, host_local);
		append_rr_header(pkt, full_service, 33, 0x8001, 120, srv_rdata);

		// 3. TXT: protocol=<16-hex>, cookie=<32-hex>, version=pyrowave-win
		std::vector<uint8_t> txt_rdata;
		auto add_txt = [&](const std::string & kv) {
			if (kv.size() < 255)
			{
				txt_rdata.push_back(static_cast<uint8_t>(kv.size()));
				txt_rdata.insert(txt_rdata.end(), kv.begin(), kv.end());
			}
		};
		add_txt(proto_txt);
		add_txt(ck_buf);
		add_txt(ver_txt);
		append_rr_header(pkt, full_service, 16, 0x8001, 120, txt_rdata);

		// 4. A: <host>.local -> this interface's IPv4
		std::vector<uint8_t> a_rdata(4);
		std::memcpy(a_rdata.data(), &ipv4_net, 4);
		append_rr_header(pkt, host_local, 1, 0x8001, 120, a_rdata);

		in_addr iface_addr{};
		iface_addr.s_addr = ipv4_net;
		setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char *>(&iface_addr), sizeof(iface_addr));
		sendto(s, reinterpret_cast<const char *>(pkt.data()), static_cast<int>(pkt.size()), 0,
		       reinterpret_cast<const sockaddr *>(&mcast), sizeof(mcast));
	}
}

void MdnsAdvertiser::thread_main()
{
	SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return;

	int reuse = 1;
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

	sockaddr_in bind_addr{};
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_addr.s_addr = INADDR_ANY;
	bind_addr.sin_port = htons(5353);
	if (bind(s, reinterpret_cast<sockaddr *>(&bind_addr), sizeof(bind_addr)) == SOCKET_ERROR)
	{
		// Fallback to ephemeral port if 5353 is exclusively bound; unsolicited broadcasts still work
		bind_addr.sin_port = 0;
		bind(s, reinterpret_cast<sockaddr *>(&bind_addr), sizeof(bind_addr));
	}

	// Join mDNS multicast group on every active interface (including Steam Frame 6 GHz dongle)
	const auto init_adapters = detect_all_ipv4();
	if (init_adapters.empty())
	{
		ip_mreq mreq{};
		inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
		mreq.imr_interface.s_addr = INADDR_ANY;
		setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&mreq), sizeof(mreq));
	}
	else
	{
		for (const auto & ad: init_adapters)
		{
			ip_mreq mreq{};
			inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
			mreq.imr_interface.s_addr = ad.ipv4_net;
			setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&mreq), sizeof(mreq));
		}
	}
	unsigned char ttl = 255;
	setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char *>(&ttl), sizeof(ttl));

	auto last_announce = std::chrono::steady_clock::now() - std::chrono::seconds(20);
	std::vector<uint8_t> rx(2048);

	while (running_.load())
	{
		const auto now = std::chrono::steady_clock::now();
		if (now - last_announce >= std::chrono::seconds(5))
		{
			send_announcement(static_cast<uintptr_t>(s));
			last_announce = now;
		}

		fd_set rfds;
		FD_ZERO(&rfds);
		FD_SET(s, &rfds);
		timeval tv{0, 250'000};
		if (select(0, &rfds, nullptr, nullptr, &tv) > 0 && FD_ISSET(s, &rfds))
		{
			sockaddr_in from{};
			int flen = sizeof(from);
			int n = recvfrom(s, reinterpret_cast<char *>(rx.data()), static_cast<int>(rx.size()), 0,
			                 reinterpret_cast<sockaddr *>(&from), &flen);
			if (n > 12)
			{
				// If it's a query (QR == 0) mentioning "_wivrn", respond immediately
				if ((rx[2] & 0x80) == 0)
				{
					std::string_view sv(reinterpret_cast<const char *>(rx.data()), static_cast<size_t>(n));
					if (sv.find("_wivrn") != std::string_view::npos)
					{
						send_announcement(static_cast<uintptr_t>(s));
						last_announce = std::chrono::steady_clock::now();
					}
				}
			}
		}
	}

	closesocket(s);
}

} // namespace wivrn_win
