#pragma once
#include "network/NetworkProtocol.h"
#include <algorithm>
#include <utility>
#include <vector>

namespace AmalurNet
{
    struct QuestRecord
    {
        std::uint32_t Key = 0, State = 0; // 1 active, 2 completed
        std::int32_t Stage = -1; // authored stage ID; -1 unavailable/unloaded
    };
    static_assert(sizeof(QuestRecord) == 12);
    constexpr std::size_t MaxQuestRecords = 1280;
    struct QuestJournal
    {
        std::vector<QuestRecord> Records;
        std::uint32_t Tracked = 0, Revision = 0;
        std::uint64_t ReceivedAtMs = 0;
    };
    inline bool ValidQuestJournal(const QuestJournal& journal)
    {
        if (journal.Records.size() > MaxQuestRecords) return false;
        std::uint32_t previous = 0;
        bool tracked = journal.Tracked == 0;
        for (const auto& q : journal.Records)
        {
            if (!q.Key || q.Key <= previous || q.Stage < -1 || (q.State != 1 && q.State != 2)) return false;
            previous = q.Key;
            if (q.Key == journal.Tracked && q.State == 1) tracked = true;
        }
        return tracked;
    }
    class QuestJournalTransfer
    {
        bool present = false;
        std::uint32_t revision = 0, tracked = 0, total = 0;
        unsigned mask = 0, count = 0;
        std::vector<std::uint8_t> bytes;
    public:
        bool Accept(const Packet& p, QuestJournal& complete)
        {
            constexpr auto chunkSize = sizeof(Packet::VisualData);
            const auto expected = (std::max)(std::size_t(1), (p.VisualBytes + chunkSize - 1) / chunkSize);
            if (p.VisualBytes > MaxQuestRecords * sizeof(QuestRecord) || p.VisualBytes % sizeof(QuestRecord) ||
                p.VisualCount != expected || p.VisualIndex >= expected) return false;
            if (present && p.SnapshotRevision != revision && !IsNewer(p.SnapshotRevision, revision)) return false;
            if (!present || p.SnapshotRevision != revision)
            {
                present = true; revision = p.SnapshotRevision; tracked = p.DefinitionHandle;
                total = p.VisualBytes; count = p.VisualCount; mask = 0; bytes.assign(total, 0);
            }
            if (p.DefinitionHandle != tracked || p.VisualBytes != total || p.VisualCount != count) return false;
            const auto offset = p.VisualIndex * chunkSize;
            const auto length = (std::min)(chunkSize, total - offset);
            if (length)
            {
                if ((mask & (1u << p.VisualIndex)) && std::memcmp(bytes.data() + offset, p.VisualData, length)) return false;
                std::memcpy(bytes.data() + offset, p.VisualData, length);
            }
            mask |= 1u << p.VisualIndex;
            if (mask != ((1u << count) - 1)) return false; // partial: never publish
            QuestJournal result;
            result.Revision = revision; result.Tracked = tracked;
            result.Records.resize(total / sizeof(QuestRecord));
            if (total) std::memcpy(result.Records.data(), bytes.data(), total);
            if (!ValidQuestJournal(result)) return false;
            complete = std::move(result);
            return true;
        }
    };
}
