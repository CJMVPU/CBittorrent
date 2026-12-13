#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <map>

#include <libtorrent/time.hpp>

namespace NativeEngine
{
    // Diagnostics only. Libtorrent owns retry scheduling. Store endpoint hashes
    // in memory for at most one base interval, never sockets or peer addresses.
    class ConnectionActivity
    {
    public:
        struct Totals
        {
            int failures = 0;
            int disconnects = 0;
        };

        void disconnected(libtorrent::time_point now, std::size_t peer, bool failed)
        {
            const auto second = std::chrono::floor<std::chrono::seconds>(now);
            if (m_history.empty() || m_history.back().second != second)
                m_history.push_back({second, {}});
            auto &counts = m_history.back().counts;
            ++counts.disconnects;
            if (!failed)
                return;

            ++counts.failures;
            if (m_cooling.size() < cooldownLimit || m_cooling.contains(peer))
                m_cooling[peer] = now;
        }

        void connected(std::size_t peer)
        {
            m_cooling.erase(peer);
        }

        void expire(libtorrent::time_point now, std::chrono::seconds interval)
        {
            while (!m_history.empty() && m_history.front().second <= now - std::chrono::minutes(1))
                m_history.pop_front();

            std::erase_if(m_cooling, [cutoff = now - interval](const auto &item)
            {
                return item.second <= cutoff;
            });
        }

        Totals totals() const
        {
            Totals result;
            for (const auto &bucket : m_history)
            {
                result.failures += bucket.counts.failures;
                result.disconnects += bucket.counts.disconnects;
            }
            return result;
        }

        bool empty() const { return m_history.empty() && m_cooling.empty(); }
        std::size_t cooling() const { return m_cooling.size(); }
        static constexpr std::size_t cooldownLimit = 2048;

    private:
        struct Bucket
        {
            libtorrent::time_point second;
            Totals counts;
        };

        std::deque<Bucket> m_history;
        std::map<std::size_t, libtorrent::time_point> m_cooling;
    };
}
