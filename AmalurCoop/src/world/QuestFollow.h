#pragma once
#include "world/QuestJournalProtocol.h"
#include <map>
#include <set>
#include <vector>

// Decides which of the host's quest changes a joiner may carry out. A quest is
// followed only from a point where both players had the same state, so a save
// that is ahead, behind or on another branch is never overwritten.
namespace AmalurNet
{
    struct QuestStep
    {
        enum class Kind { Start, Stage, Complete } What;
        std::uint32_t Key;
        std::int32_t Stage;
    };

    class QuestFollower
    {
    public:
        void Reset() { baseline = false; known.clear(); agreed.clear(); applied.clear(); attempts.clear(); }

        // At most one step per call: every step runs game scripts that may
        // change other quests, so the journals are compared afresh after it.
        bool Next(const QuestJournal& host, const QuestJournal& local, QuestStep& step)
        {
            std::map<std::uint32_t, QuestRecord> mine;
            for (const auto& record : local.Records) mine.emplace(record.Key, record);
            if (!baseline)
            {
                for (const auto& record : host.Records) known.insert(record.Key);
                for (const auto& record : local.Records) known.insert(record.Key);
                baseline = true;
            }
            bool found = false;
            for (const auto& record : host.Records)
            {
                const auto at = mine.find(record.Key);
                if (at == mine.end())
                {
                    // Started by the host during this session.
                    if (!found && !known.count(record.Key) && record.State == 1 && Try(record))
                    { step = { QuestStep::Kind::Start, record.Key, record.Stage }; applied.insert(record.Key); found = true; }
                    continue;
                }
                const auto& own = at->second;
                if (own.State == record.State && own.Stage == record.Stage)
                {
                    if (own.Stage >= 0) agreed[record.Key] = own;
                    applied.erase(record.Key); attempts.erase(record.Key);
                    continue;
                }
                // The result of our own last step is where we continue from.
                if (applied.count(record.Key) && own.Stage >= 0) agreed[record.Key] = own;
                const auto from = agreed.find(record.Key);
                if (found || from == agreed.end() || own.State != 1 || own.Stage != from->second.Stage || from->second.State != 1) continue;
                if (record.Stage >= 0 && record.Stage != own.Stage)
                {
                    if (!Try(record)) continue;
                    step = { QuestStep::Kind::Stage, record.Key, record.Stage };
                }
                else if (record.State == 2)
                {
                    if (!Try(record)) continue;
                    step = { QuestStep::Kind::Complete, record.Key, record.Stage };
                }
                else continue;
                applied.insert(record.Key); found = true;
            }
            return found;
        }

    private:
        struct Attempt { QuestRecord Target; unsigned Count; };
        bool Try(const QuestRecord& target)
        {
            auto& attempt = attempts[target.Key];
            if (attempt.Target.State != target.State || attempt.Target.Stage != target.Stage) attempt = { target, 0 };
            return attempt.Count++ < 5;
        }
        bool baseline = false;
        std::set<std::uint32_t> known, applied;
        std::map<std::uint32_t, QuestRecord> agreed;
        std::map<std::uint32_t, Attempt> attempts;
    };
}
