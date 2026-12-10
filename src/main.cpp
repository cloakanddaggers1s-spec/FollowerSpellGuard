namespace
{
    constexpr std::uint32_t kSerializationID      = 'FSPG';
    constexpr std::uint32_t kRecordSnapshots      = 'SNAP';
    constexpr std::uint32_t kSerializationVersion = 1;
    constexpr RE::FormID    kCurrentFollowerFacID = 0x0005C84E;

    constexpr std::uint32_t kPass1DelayMs = 2500;
    constexpr std::uint32_t kPass2DelayMs = 6000;

    std::mutex g_mutex;
    std::unordered_map<RE::FormID, std::vector<RE::FormID>> g_snapshots;
    std::atomic<std::uint64_t> g_loadGen{ 0 };
    RE::TESFaction* g_followerFaction = nullptr;

    void InitLog()
    {
        auto path = logs::log_directory();
        if (!path) {
            return;
        }
        *path /= "FollowerSpellGuard.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto logger = std::make_shared<spdlog::logger>("global log", std::move(sink));
        logger->set_level(spdlog::level::info);
        logger->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(logger));
        spdlog::set_pattern("[%H:%M:%S] [%l] %v");
    }

    bool IsCastableSpell(const RE::SpellItem* a_spell)
    {
        return a_spell && a_spell->GetSpellType() == RE::MagicSystem::SpellType::kSpell;
    }

    std::vector<RE::Actor*> GetActiveFollowers()
    {
        std::vector<RE::Actor*> out;
        auto* lists = RE::ProcessLists::GetSingleton();
        if (!lists) {
            return out;
        }
        std::unordered_set<RE::FormID> seen;
        for (const auto& handle : lists->highActorHandles) {
            auto ptr = handle.get();
            auto* actor = ptr.get();
            if (!actor || actor->IsPlayerRef() || actor->IsDead() || actor->IsDisabled()) {
                continue;
            }
            const bool isFollower =
                actor->IsPlayerTeammate() ||
                (g_followerFaction && actor->IsInFaction(g_followerFaction));
            if (isFollower && seen.insert(actor->GetFormID()).second) {
                out.push_back(actor);
            }
        }
        return out;
    }

    std::vector<RE::FormID> CaptureSpells(RE::Actor* a_actor)
    {
        std::vector<RE::FormID> spells;
        std::unordered_set<RE::FormID> seen;

        for (auto* sp : a_actor->GetActorRuntimeData().addedSpells) {
            if (IsCastableSpell(sp) && seen.insert(sp->GetFormID()).second) {
                spells.push_back(sp->GetFormID());
            }
        }
        if (auto* base = a_actor->GetActorBase()) {
            if (auto* list = base->GetSpellList(); list && list->spells) {
                for (std::uint32_t i = 0; i < list->numSpells; ++i) {
                    auto* sp = list->spells[i];
                    if (IsCastableSpell(sp) && seen.insert(sp->GetFormID()).second) {
                        spells.push_back(sp->GetFormID());
                    }
                }
            }
        }
        return spells;
    }

    void RemoveUniqueBaseSpell(RE::TESNPC* a_npc, RE::SpellItem* a_spell)
    {
        if (!a_npc || !a_spell || !a_npc->IsUnique()) {
            return;
        }
        auto* list = a_npc->GetSpellList();
        if (!list || !list->spells || list->numSpells == 0) {
            return;
        }
        for (std::uint32_t i = 0; i < list->numSpells; ) {
            if (list->spells[i] == a_spell) {
                for (std::uint32_t j = i + 1; j < list->numSpells; ++j) {
                    list->spells[j - 1] = list->spells[j];
                }
                list->spells[list->numSpells - 1] = nullptr;
                --list->numSpells;
            } else {
                ++i;
            }
        }
    }

    void RestoreAll()
    {
        std::unordered_map<RE::FormID, std::vector<RE::FormID>> copy;
        {
            std::scoped_lock lock(g_mutex);
            copy = g_snapshots;
        }

        for (const auto& [actorID, savedSpells] : copy) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(actorID);
            if (!actor || actor->IsDead()) {
                continue;
            }

            std::unordered_set<RE::FormID> allowed(savedSpells.begin(), savedSpells.end());

            for (const auto spellID : savedSpells) {
                auto* sp = RE::TESForm::LookupByID<RE::SpellItem>(spellID);
                if (IsCastableSpell(sp) && !actor->HasSpell(sp)) {
                    actor->AddSpell(sp);
                    logs::info("[RESTORE] '{}' + '{}' (0x{:08X})", actor->GetName(), sp->GetName(), spellID);
                }
            }

            std::vector<RE::SpellItem*> extraAdded;
            for (auto* sp : actor->GetActorRuntimeData().addedSpells) {
                if (IsCastableSpell(sp) && !allowed.contains(sp->GetFormID())) {
                    extraAdded.push_back(sp);
                }
            }
            for (auto* sp : extraAdded) {
                actor->RemoveSpell(sp);
                logs::info("[REMOVE-ADDED] '{}' - '{}' (0x{:08X})", actor->GetName(), sp->GetName(), sp->GetFormID());
            }

            if (auto* base = actor->GetActorBase(); base && base->IsUnique()) {
                std::vector<RE::SpellItem*> extraBase;
                if (auto* list = base->GetSpellList(); list && list->spells) {
                    for (std::uint32_t i = 0; i < list->numSpells; ++i) {
                        auto* sp = list->spells[i];
                        if (IsCastableSpell(sp) && !allowed.contains(sp->GetFormID())) {
                            extraBase.push_back(sp);
                        }
                    }
                }
                for (auto* sp : extraBase) {
                    RemoveUniqueBaseSpell(base, sp);
                    logs::info("[REMOVE-BASE] '{}' - '{}' (0x{:08X})", actor->GetName(), sp->GetName(), sp->GetFormID());
                }
            }
        }
    }

    void ScheduleRestore()
    {
        const auto gen = ++g_loadGen;
        std::thread([gen]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(kPass1DelayMs));
            if (g_loadGen.load() != gen) {
                return;
            }
            if (auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([gen]() {
                    if (g_loadGen.load() == gen) {
                        RestoreAll();
                    }
                });
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(kPass2DelayMs - kPass1DelayMs));
            if (g_loadGen.load() != gen) {
                return;
            }
            if (auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([gen]() {
                    if (g_loadGen.load() == gen) {
                        RestoreAll();
                    }
                });
            }
        }).detach();
    }

    void OnSave(SKSE::SerializationInterface* a_intfc)
    {
        auto followers = GetActiveFollowers();
        std::scoped_lock lock(g_mutex);
        for (auto* actor : followers) {
            g_snapshots[actor->GetFormID()] = CaptureSpells(actor);
        }

        if (!a_intfc->OpenRecord(kRecordSnapshots, kSerializationVersion)) {
            return;
        }
        const auto count = static_cast<std::uint32_t>(g_snapshots.size());
        a_intfc->WriteRecordData(count);
        for (const auto& [actorID, spells] : g_snapshots) {
            a_intfc->WriteRecordData(actorID);
            const auto n = static_cast<std::uint32_t>(spells.size());
            a_intfc->WriteRecordData(n);
            for (const auto spellID : spells) {
                a_intfc->WriteRecordData(spellID);
            }
        }
    }

    void OnLoad(SKSE::SerializationInterface* a_intfc)
    {
        std::scoped_lock lock(g_mutex);
        g_snapshots.clear();

        std::uint32_t type = 0, version = 0, length = 0;
        while (a_intfc->GetNextRecordInfo(type, version, length)) {
            if (type != kRecordSnapshots || version != kSerializationVersion) {
                continue;
            }
            std::uint32_t count = 0;
            if (!a_intfc->ReadRecordData(count)) {
                break;
            }
            for (std::uint32_t i = 0; i < count; ++i) {
                RE::FormID rawActor = 0;
                std::uint32_t n = 0;
                if (!a_intfc->ReadRecordData(rawActor) || !a_intfc->ReadRecordData(n)) {
                    break;
                }
                RE::FormID actorID = 0;
                const bool valid = a_intfc->ResolveFormID(rawActor, actorID);
                std::vector<RE::FormID> spells;
                spells.reserve(n);
                for (std::uint32_t j = 0; j < n; ++j) {
                    RE::FormID rawSpell = 0;
                    if (!a_intfc->ReadRecordData(rawSpell)) {
                        break;
                    }
                    RE::FormID spellID = 0;
                    if (valid && a_intfc->ResolveFormID(rawSpell, spellID)) {
                        spells.push_back(spellID);
                    }
                }
                if (valid) {
                    g_snapshots[actorID] = std::move(spells);
                }
            }
        }
    }

    void OnRevert(SKSE::SerializationInterface*)
    {
        ++g_loadGen;
        std::scoped_lock lock(g_mutex);
        g_snapshots.clear();
    }

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        if (!a_msg) {
            return;
        }
        if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
            g_followerFaction = RE::TESForm::LookupByID<RE::TESFaction>(kCurrentFollowerFacID);
        } else if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame) {
            ScheduleRestore();
        }
    }
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    InitLog();
    logs::info("FollowerSpellGuard (plug-and-play) loaded.");

    if (auto* msg = SKSE::GetMessagingInterface()) {
        msg->RegisterListener(OnMessage);
    }
    if (auto* ser = SKSE::GetSerializationInterface()) {
        ser->SetUniqueID(kSerializationID);
        ser->SetSaveCallback(OnSave);
        ser->SetLoadCallback(OnLoad);
        ser->SetRevertCallback(OnRevert);
    }
    return true;
}
