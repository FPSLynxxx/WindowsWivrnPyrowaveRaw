#include "mdns_advertiser.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>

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

uint32_t MdnsAdvertiser::detect_lan_ipv4() const
{
	ULONG buf_len = 16384;
	std::vector<uint8_t> buf(buf_len);
	auto * addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, addrs, &buf_len) != NO_ERROR)
		return htonl(INADDR_LOOPBACK);

	uint32_t fallback = htonl(INADDR_LOOPBACK);
	for (auto * a = addrs; a != nullptr; a = a->Next)
	{
		if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
			continue;
		for (auto * u = a->FirstUnicastAddress; u != nullptr; u = u->Next)
		{
			if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
				continue;
			auto * sin = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr);
			uint32_t ip_h = ntohl(sin->sin_addr.s_addr);
			// Prefer RFC1918 private LAN (192.168.x.x, 10.x.x.x, 172.16-31.x.x)
			if ((ip_h >> 16) == 0xC0A8 || (ip_h >> 24) == 10 || ((ip_h >> 20) == 0xAC1))
				return sin->sin_addr.s_addr;
			fallback = sin->sin_addr.s_addr;
		}
	}
	return fallback;
}

void MdnsAdvertiser::send_announcement(uintptr_t sock_val)
{
	SOCKET s = static_cast<SOCKET>(sock_val);
	if (s == INVALID_SOCKET)
		return;

	const std::string service_type = "_wivrn._tcp.local";
	const std::string full_service = instance_name_ + "." + service_type;
	const std::string host_local = hostname_ + ".local";
	const uint32_t ipv4_net = detect_lan_ipv4();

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
	char proto_txt[48]{};
	std::snprintf(proto_txt, sizeof(proto_txt), "protocol=%016llx", static_cast<unsigned long long>(protocol_version_));
	std::string cookie_txt = "cookie=" + cookie_;
	std::string ver_txt = "version=pyrowave-win";
	std::vector<uint8_t> txt_rdata;
	auto add_txt = [&](const std::string & kv) {
		if (kv.size() < 255)
		{
			txt_rdata.push_back(static_cast<uint8_t>(kv.size()));
			txt_rdata.insert(txt_rdata.end(), kv.begin(), kv.end());
		}
	};
	add_txt(proto_txt);
	add_txt(cookie_txt);
	add_txt(ver_txt);
	append_rr_header(pkt, full_service, 16, 0x8001, 120, txt_rdata);

	// 4. A: <host>.local -> LAN IPv4
	std::vector<uint8_t> a_rdata(4);
	std::memcpy(a_rdata.data(), &ipv4_net, 4);
	append_rr_header(pkt, host_local, 1, 0x8001, 120, a_rdata);

	sockaddr_in mcast{};
	mcast.sin_family = AF_INET;
	mcast.sin_port = htons(5353);
	inet_pton(AF_INET, "224.0.0.251", &mcast.sin_addr);
	sendto(s, reinterpret_cast<const char *>(pkt.data()), static_cast<int>(pkt.size()), 0,
	       reinterpret_cast<const sockaddr *>(&mcast), sizeof(mcast));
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

	ip_mreq mreq{};
	inet_pton(AF_INET, "224.0.0.251", &mreq.imr_multiaddr);
	mreq.imr_interface.s_addr = INADDR_ANY;
	setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char *>(&mreq), sizeof(mreq));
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
