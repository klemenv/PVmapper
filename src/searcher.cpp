#include "dnscache.hpp"
#include "logging.hpp"
#include "searcher.hpp"

#include <algorithm>
#include <cstdint>
#include <fcntl.h>
#include <random>
#include <vector>

Searcher::Searcher(const std::string& ip, uint16_t port, const std::vector<uint32_t>& searchIntervals, const std::shared_ptr<Protocol>& protocol, PvFoundCb& foundPvCb)
    : m_searchIntervals(searchIntervals)
    , m_protocol(protocol)
    , m_foundPvCb(foundPvCb)
    , m_searchIp(ip)
    , m_searchPort(port)
{
    m_sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (m_sock < 0) {
        throw SocketException("failed to create socket - {errno}");
    }

    int enable = 1;
    if (::setsockopt(m_sock, SOL_SOCKET, SO_BROADCAST, &enable, sizeof(enable)) < 0) {
        throw SocketException("failed to enable broadcast on socket - {errno}");
    }

    if (::fcntl(m_sock, F_SETFL, fcntl(m_sock, F_GETFL, 0) | O_NONBLOCK) == -1) {
        throw SocketException("failed to set socket non-blocking", errno);
    }

    m_addr = {}; // avoid using memset()
    m_addr.sin_family = AF_INET;
    m_addr.sin_port = ::htons(port);
    if (::inet_aton(ip.c_str(), reinterpret_cast<in_addr*>(&m_addr.sin_addr.s_addr)) == 0) {
        throw SocketException("invalid IP address - {errno}");
    }

    // Convert intervals from seconds to milliseconds
    for (auto& interval: m_searchIntervals) {
        interval *= 1000;
    }

    // Start every search with 3 packets: one right now, then after 0.1s and 0.2s
    m_searchIntervals.insert(m_searchIntervals.begin(), 200);
    m_searchIntervals.insert(m_searchIntervals.begin(), 100);

    m_lastSearch = std::chrono::steady_clock::now();
}

uint32_t Searcher::getNextChanId()
{
    do {
        ++m_chanId;
    } while (m_chanIds.count(m_chanId) > 0);
    return m_chanId;
}

bool Searcher::addPV(const std::string& pvname)
{
    auto now = std::chrono::steady_clock::now();
    auto it = m_pvs.find(pvname);
    if (it != m_pvs.end()) {
        // We're already searching for this PV
        it->second.lastSearched = now;
        return false;
    }

    auto chanId = getNextChanId();
    auto [insertedIt, _] = m_pvs.emplace(pvname, SearchedPV{chanId, pvname, now, now, m_searchIntervals});
    m_chanIds[chanId] = &insertedIt->second;

    return true;
}

void Searcher::removePV(const std::string& pvname)
{
    auto it = m_pvs.find(pvname);
    if (it != m_pvs.end()) {
        m_chanIds.erase(it->second.chanId);
        m_pvs.erase(it);
    }
}

void Searcher::processIncoming()
{
    char buffer[4096];
    struct sockaddr_in remoteAddr;
    socklen_t remoteAddrLen = sizeof(remoteAddr);
    auto recvd = ::recvfrom(m_sock, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&remoteAddr), &remoteAddrLen);
    while (recvd > 0) {
        char iocIp[20] = {0};
        ::inet_ntop(AF_INET, &remoteAddr.sin_addr, iocIp, sizeof(iocIp)-1);
        uint16_t udpPort = ::ntohs(remoteAddr.sin_port);

        // Decode TCP port from the response packet
        auto [_, iocPort] = m_protocol->parseIocAddr(iocIp, udpPort, {buffer, buffer+recvd});

        LOG_DEBUG("Received UDP packet (", recvd, " bytes) from ", DnsCache::resolveIP(iocIp), ":", iocPort, ", potential PV(s) search response");

        auto responses = m_protocol->parseSearchResponse({buffer, buffer+recvd});
        for (auto& [chanId, rsp]: responses) {
            // IOC might have returned 255.255.255.255 in the CA reply for the client
            // to use the IP address from the socket. But this doesn't work when
            // nameserver is in between, so we need to set the IOC's IP in the packet.
            m_protocol->updateSearchReply(rsp, iocIp, iocPort);

            auto it = m_chanIds.find(chanId);
            if (it != m_chanIds.end()) {
                auto pvname = it->second->pvname;

                m_chanIds.erase(it);
                m_pvs.erase(pvname);

                LOG_VERBOSE("Found ", pvname, " on ", DnsCache::resolveIP(iocIp), ":", iocPort);
                m_foundPvCb(pvname, iocIp, iocPort, rsp);
            }
        }
        recvd = ::recvfrom(m_sock, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&remoteAddr), &remoteAddrLen);
    }
}

void Searcher::processOutgoing()
{
    // Enforce 10Hz processing, but leave just a bit of tolerance
    auto now = std::chrono::steady_clock::now();
    auto diff = now - m_lastSearch;
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(diff).count();
    if (duration < 99) {
        return;
    }
    m_lastSearch = now;

    static constexpr size_t maxPvsPerTick = 50;
    static std::mt19937 rng(std::random_device{}());

    std::vector<std::pair<uint32_t, std::string>> pvs;
    pvs.reserve(maxPvsPerTick);

    for (auto& [name, pv]: m_pvs) {
        if (pv.nextSearch <= now) {
            pvs.emplace_back(pv.chanId, pv.pvname);
            uint32_t intervalMs = pv.intervals.front();
            if (intervalMs >= 1000) {
                // Introduce jitter which will distribute the searched PVs over time,
                // especially the ones that don't resolve for a loong time.
                std::uniform_int_distribution<uint32_t> dist(0, intervalMs / 10);
                intervalMs += dist(rng);
            }
            pv.nextSearch = now + std::chrono::milliseconds(intervalMs);
            if (pv.intervals.size() > 1) {
                pv.intervals.erase(pv.intervals.begin());
            }
            if (pvs.size() >= maxPvsPerTick) {
                break;
            }
        }
    }

    // Send some PVs in each iteration depending how large packets are allowed by a given protol.
    // Keep iterating until there's more PVs to search for
    while (pvs.empty() == false) {
        const auto [msg, nPvs] = m_protocol->createSearchRequest(pvs);

        std::string tmp;
        std::for_each(pvs.begin(), pvs.begin()+nPvs, [&tmp](auto& jt) { tmp += jt.second + ","; });
        tmp.pop_back();
        LOG_VERBOSE("Sending search request for ", tmp, " to ", DnsCache::resolveIP(m_searchIp), ":", m_searchPort);

        ::sendto(m_sock, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr *>(&m_addr), sizeof(sockaddr_in));

        pvs.erase(pvs.begin(), pvs.begin() + nPvs);
    }
}

std::pair<uint32_t, uint32_t> Searcher::purgePVs(unsigned maxtime)
{
    unsigned nPurged = 0;
    auto now = std::chrono::steady_clock::now();
    for (auto it = m_pvs.begin(); it != m_pvs.end();) {
        auto duration = std::chrono::duration_cast<std::chrono::seconds>(now - it->second.lastSearched).count();
        if (duration > maxtime) {
            LOG_VERBOSE("Purged ", it->second.pvname, ", last searched ", duration, " seconds ago");
            m_chanIds.erase(it->second.chanId);
            it = m_pvs.erase(it);
            nPurged++;
        } else {
            it++;
        }
    }

    return std::make_pair(nPurged, static_cast<uint32_t>(m_pvs.size()));
}
