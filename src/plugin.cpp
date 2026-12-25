#include "API/ARK/Ark.h"
#include "API/UE/Containers/ScriptArray.h"
#include "json.hpp"

#include "transport.hpp"
#include "journal.hpp"
#include "roster_delta.hpp"
#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace {
constexpr auto plugin_id = L"ClusterTribes";
constexpr auto status_command = L"/ctstatus";
constexpr auto admin_command = L"ClusterTribes.Admin";
std::string map_id, token;
unsigned short service_port = 0;
bool paused = true, healthy = false, applying = false;
Json tribes = Json::array();
std::set<int> conflicts;
Journal journal;
std::set<std::string> in_flight;
std::map<int, Json> ownership_reports;
std::set<std::string> sticky_warnings;

struct Request {
    std::string action;
    Json data;
    std::function<void(int, const Json&)> done;
};

struct Result {
    int status;
    Json data;
    std::function<void(int, const Json&)> done;
};

std::mutex io_mutex;
std::condition_variable io_ready;
std::deque<Request> requests;
std::deque<Result> results;
bool shutdown = false, fetch_pending = false;
std::thread worker;

void Network()
{
    for (;;) {
        std::unique_lock lock(io_mutex);
        io_ready.wait(lock, [] { return shutdown || !requests.empty(); });
        if (shutdown) return;
        auto request = std::move(requests.front());
        requests.pop_front();
        lock.unlock();
        std::pair<int, Json> reply{0, {}};
        try { reply = Call(service_port, map_id, token, request.action, request.data); }
        catch (const std::exception&) {}
        lock.lock();
        results.push_back({reply.first, std::move(reply.second), std::move(request.done)});
    }
}

void Queue(std::string action, Json data, std::function<void(int, const Json&)> done)
{
    {
        std::scoped_lock lock(io_mutex);
        requests.push_back({std::move(action), std::move(data), std::move(done)});
    }
    io_ready.notify_one();
}

bool ValidAccount(const std::string& eos)
{
    return eos.size() == 32 && eos.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string Account(AShooterPlayerController* controller)
{
    if (!controller) return {};
    return AsaApi::IApiUtils::GetEOSIDFromController(controller).ToString();
}

std::string AccountFor(unsigned int player)
{
    FString eos;
    AsaApi::GetApiUtils().GetShooterGameMode()->GetSteamIDStringForPlayerID(&eos, player);
    return eos.ToString();
}

AShooterPlayerController* Find(const std::string& eos)
{
    return AsaApi::GetApiUtils().FindPlayerFromEOSID(FString::FromString(eos));
}

void WarnOnce(const std::string& message)
{
    if (sticky_warnings.insert(message).second)
        Log::GetLog()->warn("{}", message);
}

template<class T>
class NativeStruct {
public:
    NativeStruct() : type_(T::StaticStruct())
    {
        if (!type_ || type_->PropertiesSizeField() <= 0) throw std::runtime_error("native struct unavailable");
        data_ = FMemory::Malloc(type_->PropertiesSizeField(), type_->MinAlignmentField());
        type_->InitializeStruct(data_, 1);
    }
    ~NativeStruct()
    {
        if (owns_contents_) type_->DestroyStruct(data_, 1);
        FMemory::Free(data_);
    }
    NativeStruct(const NativeStruct&) = delete;
    NativeStruct& operator=(const NativeStruct&) = delete;
    T* get() const { return static_cast<T*>(data_); }

    T* PassByValue()
    {
        // The Windows ABI passes these structs by address and the callee destroys
        // the argument. We still own the memory that holds the struct itself.
        owns_contents_ = false;
        return get();
    }
private:
    UScriptStruct* type_;
    void* data_;
    bool owns_contents_ = true;
};

struct Applying {
    Applying() : previous(applying) { applying = true; }
    ~Applying() { applying = previous; }
    bool previous;
};

#define RANK_NUMBERS(X) X(RankGroupRank) X(InventoryRank) X(StructureActivationRank) \
    X(NewStructureActivationRank) X(NewStructureInventoryRank) X(PetOrderRank) X(PetRidingRank) \
    X(InviteToGroupRank) X(MaxPromotionGroupRank) X(MaxDemotionGroupRank) X(MaxBanishmentGroupRank) \
    X(NumInvitesRemaining) X(TeleportMembersRank) X(TeleportDinosRank)
#define RANK_FLAGS(X) X(bPreventStructureDemolish) X(bPreventStructureAttachment) \
    X(bPreventStructureBuildInRange) X(bPreventUnclaiming) X(bAllowInvites) X(bLimitInvites) \
    X(bAllowDemotions) X(bAllowPromotions) X(bAllowBanishments) X(bPreventWirelessCrafting) \
    X(bDefaultRank) X(bAllowPing) X(bAllowRallyPoint)

auto RankStride()
{
    auto* type = FTribeRankGroup::StaticStruct();
    if (!type || type->PropertiesSizeField() <= 0 || type->MinAlignmentField() <= 0)
        throw std::runtime_error("native rank layout unavailable");
    const auto alignment = static_cast<unsigned>(type->MinAlignmentField());
    return (type->PropertiesSizeField() + alignment - 1) & ~(alignment - 1);
}

FTribeRankGroup& RankAt(FTribeData& tribe, int index)
{
    auto& ranks = tribe.TribeRankGroupsField();
    return *reinterpret_cast<FTribeRankGroup*>(reinterpret_cast<char*>(ranks.GetData()) + RankStride() * index);
}

Json RankJson(FTribeRankGroup& rank)
{
    Json numbers = Json::array(), flags = Json::array();
#define NUMBER(field) numbers.push_back(rank.field##Field());
#define FLAG(field) flags.push_back(rank.field##Field().Get());
    RANK_NUMBERS(NUMBER)
    RANK_FLAGS(FLAG)
#undef NUMBER
#undef FLAG
    return {{"name",rank.RankGroupNameField().ToStringUTF8()}, {"numbers",numbers}, {"flags",flags}};
}

void WriteRank(FTribeRankGroup& rank, const Json& desired)
{
    rank.RankGroupNameField() = FString::FromStringUTF8(desired.at("name").get<std::string>());
    std::size_t n = 0, f = 0;
#define NUMBER(field) rank.field##Field() = desired.at("numbers").at(n++).get<unsigned char>();
#define FLAG(field) rank.field##Field() = desired.at("flags").at(f++).get<bool>();
    RANK_NUMBERS(NUMBER)
    RANK_FLAGS(FLAG)
#undef NUMBER
#undef FLAG
}

void ResizeRanks(FTribeData& tribe, int count)
{
    auto& groups = tribe.TribeRankGroupsField();
    if (groups.Num() == count) return;
    auto& array = reinterpret_cast<FScriptArray&>(groups);
    auto* type = FTribeRankGroup::StaticStruct();
    const auto stride = RankStride();
    const auto align = static_cast<unsigned>(type->MinAlignmentField());
    if (count < groups.Num()) {
        type->DestroyStruct(&RankAt(tribe, count), groups.Num() - count);
        array.Remove(count, groups.Num() - count, stride, align);
    } else {
        const int previous = groups.Num();
        array.Add(count - previous, stride, align);
        type->InitializeStruct(&RankAt(tribe, previous), count - previous);
    }
}

const Json* ByLocal(int local)
{
    for (const auto& t : tribes) {
        if (t.at("local_id").is_number_integer() && t.at("local_id").get<int>() == local) return &t;
    }
    return nullptr;
}

const Json* ForAccount(const std::string& eos)
{
    for (const auto& t : tribes) {
        if (t.at("roster").at("members").contains(eos)) return &t;
    }
    return nullptr;
}

std::string EventId()
{
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) throw std::runtime_error("could not allocate event ID");
    wchar_t string[39]{};
    StringFromGUID2(guid, string, 39);
    std::string result;
    result.reserve(36);
    for (int i=1; i<37; ++i) result.push_back(static_cast<char>(string[i]));
    return result;
}

// Read only properties of a native tribe that the game has already loaded.
Json ReadNative(FTribeData& data, const Json& prior = Json())
{
    Json roster{{"name", data.TribeNameField().ToStringUTF8()},
                {"members", Json::object()}, {"ranks", Json::array()}};
    auto& ids = data.MembersPlayerDataIDField();
    auto& ranks = data.MembersRankGroupsField();
    auto& admins = data.TribeAdminsField();
    if (ranks.Num() != 0 && ranks.Num() != ids.Num())
        throw std::runtime_error("native roster and rank counts differ");
    for (int i = 0; i < ids.Num(); ++i) {
        const auto id = ids[i];
        auto eos = AccountFor(id);
        if (prior.is_object()) {
            for (auto it = prior.at("members").begin(); it != prior.at("members").end(); ++it) {
                if (it.value().at("survivor") == id) { eos = it.key(); break; }
            }
        }
        if (!ValidAccount(eos)) throw std::runtime_error("tribe has an unresolved account ID");
        const char* role = id == data.OwnerPlayerDataIDField() ? "owner"
                        : admins.Contains(id) ? "admin" : "member";
        roster["members"][eos] = {{"survivor",id},{"role",role},{"rank",ranks.Num() ? int(ranks[i]) : 255}};
    }
    for (int index = 0; index < data.TribeRankGroupsField().Num(); ++index)
        roster["ranks"].push_back(RankJson(RankAt(data,index)));
    return roster;
}

std::string JoinKey(std::int64_t id) { return "join:" + std::to_string(id); }
std::string EditKey(int local) { return "edit:" + std::to_string(local); }

bool HasJoin(std::int64_t id)
{
    const auto key = JoinKey(id);
    return journal.Entries().contains(key) || in_flight.contains(key);
}

bool HasEdit(int local) { return journal.Entries().contains(EditKey(local)); }

bool TemporaryFailure(int status)
{
    return status == 0 || status == 408 || status == 429 || status >= 500;
}

void CompleteReservation(const std::string& key, Json entry)
{
    const auto& request = entry.at("data");
    const auto id = request.at("tribe").get<std::int64_t>();
    const auto* desired = ForAccount(request.at("account").get<std::string>());
    const bool for_player = entry.at("for_player");
    auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
    auto* pc = for_player ? Find(request.at("account").get<std::string>()) : nullptr;
    const bool can_create = mode && AsaApi::GetApiUtils().GetStatus() == AsaApi::ServerStatus::Ready &&
                            desired && desired->at("id") == id &&
                            (for_player ? (!paused && pc && pc->GetPlayerCharacter() && pc->GetShooterPlayerState() &&
                                           pc->GetShooterPlayerState()->GetTribeId() == 0) : paused);
    if (!can_create) {
        entry["action"] = "release";
        journal.Put(key, std::move(entry));
        return;
    }
    // A crash from this point until we save the local ID requires explicit review.
    entry["action"] = "creating";
    journal.Put(key, entry);
    Applying scope;
    auto name = FString::FromStringUTF8(desired->at("roster").at("name").get<std::string>());
    const int local = mode->ForceCreateTribe(&name, 0);
    if (local <= 0) {
        WarnOnce("Native tribe creation returned no ID. Review the reservation before retrying.");
        return;
    }
    entry["action"] = "bind";
    entry["data"]["local_id"] = local;
    journal.Put(key, std::move(entry));
}

void PumpJournal()
{
    if (!healthy) return;
    for (auto it = journal.Entries().begin(); it != journal.Entries().end(); ++it) {
        const auto& entry = it.value();
        const auto action = entry.at("action").get<std::string>();
        if (action == "editing" || action == "creating" || entry.value("blocked", false)) continue;
        const auto key = it.key();
        if (!in_flight.insert(key).second) continue;
        try {
            Queue(action, entry.at("data"), [key](int status, const Json& result) {
                in_flight.erase(key);
                if (TemporaryFailure(status)) {
                    healthy = false;
                    return;
                }
                auto work = journal.Entries().at(key);
                const auto action = work.at("action").get<std::string>();
                if (status == 200 && action == "reserve") {
                    if (result.value("reservation", std::string{}) != work.at("data").at("reservation")) {
                        work["blocked"] = true;
                        journal.Put(key, std::move(work));
                        WarnOnce("Roster service returned a different reservation ticket. Review before creating a local tribe.");
                        return;
                    }
                    CompleteReservation(key, std::move(work));
                    return;
                }
                if (status == 200) {
                    journal.Erase(key);
                    healthy = false; // Wait for the shared snapshot before reconciling.
                    if (action == "bind" || action == "release")
                        Log::GetLog()->info("Tribe {} request {} completed.", key, action);
                    return;
                }
                work["blocked"] = true;
                journal.Put(key, std::move(work));
                Log::GetLog()->warn("Tribe {} request {} requires review (status {}).", key, action, status);
            });
        } catch (...) {
            in_flight.erase(key);
            throw;
        }
    }
}

void PrepareDestination(std::int64_t id, const std::string& eos, bool require_player)
{
    if (HasJoin(id)) return;
    journal.Put(JoinKey(id), {{"action","reserve"},{"for_player",require_player},
                             {"data",{{"tribe",id},{"account",eos},{"reservation",EventId()}}}});
}

void ApplyPlayer(AShooterPlayerController* pc)
{
    if (!pc || !pc->GetPlayerCharacter()) return;
    auto* ps = pc->GetShooterPlayerState();
    const auto eos = Account(pc);
    if (!ps || !ValidAccount(eos)) return;
    const auto current = ps->GetTribeId();
    if (conflicts.contains(current) || HasEdit(current)) return;
    auto* desired = ForAccount(eos);
    auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
    if (!mode) return;
    const auto player = static_cast<unsigned int>(AsaApi::IApiUtils::GetPlayerID(pc));
    Applying internal;
    if (!desired) {
        if (ByLocal(current)) mode->RemovePlayerFromTribe(current, player, false);
        return;
    }
    const std::int64_t id = desired->at("id");
    if (HasJoin(id)) return;
    const auto& roster = desired->at("roster");
    if (roster.at("members").at(eos).at("survivor") != player) {
        WarnOnce("Authenticated account has a different survivor ID; local membership requires review.");
        return;
    }
    if (desired->at("local_id").is_null()) {
        if (current != 0 || desired->at("pending").get<bool>()) return;
        PrepareDestination(id, eos, true);
        return;
    }
    const int local = desired->at("local_id");
    if (current != 0 && current != local) {
        WarnOnce("A player already belongs to a different local tribe; leaving local membership in place.");
        return;
    }
    if (conflicts.contains(local) || HasEdit(local)) return;
    NativeStruct<FTribeData> native;
    auto* t = native.get();
    if (!mode->GetOrLoadTribeData(local,t,ETribeDataExclude::TribeNone)) {
        WarnOnce("Linked local tribe could not be loaded.");
        return;
    }
    if (current == 0) {
        if (!ps->AddToTribe(t,false,true,false,nullptr) || ps->GetTribeId() != local) {
            WarnOnce("Native member addition did not produce the expected local tribe ID.");
            return;
        }
        if (!mode->GetOrLoadTribeData(local,t,ETribeDataExclude::TribeNone)) return;
    }
    auto& members = t->MembersPlayerDataIDField();
    auto& groups = t->MembersRankGroupsField();
    auto& admins = t->TribeAdminsField();
    const auto& ranks = roster.at("ranks");
    bool changed = false;
    const auto tribe_name = roster.at("name").get<std::string>();
    if (t->TribeNameField().ToStringUTF8() != tribe_name) {
        t->TribeNameField() = FString::FromStringUTF8(tribe_name);
        changed = true;
    }
    if (t->TribeRankGroupsField().Num() != static_cast<int>(ranks.size())) {
        ResizeRanks(*t, static_cast<int>(ranks.size()));
        changed = true;
    }
    for (int i = 0; i < static_cast<int>(ranks.size()); ++i) {
        if (RankJson(RankAt(*t,i)) != ranks[i]) { WriteRank(RankAt(*t,i),ranks[i]); changed = true; }
    }
    if (groups.Num() != members.Num()) {
        const auto old_size = groups.Num();
        groups.SetNum(members.Num());
        for (int i = old_size; i < groups.Num(); ++i) groups[i] = 255;
        changed = true;
    }
    for (auto it = roster.at("members").begin(); it != roster.at("members").end(); ++it) {
        const unsigned int sid = it.value().at("survivor");
        const auto index = members.Find(sid);
        const auto role = it.value().at("role").get<std::string>();
        if (role == "owner" && t->OwnerPlayerDataIDField() != sid) {
            t->OwnerPlayerDataIDField() = sid;
            changed = true;
        }
        if (index < 0) continue;
        const bool admin = role != "member";
        if (admin && !admins.Contains(sid)) { admins.Add(sid); changed = true; }
        if (!admin && admins.Contains(sid)) { admins.Remove(sid); changed = true; }
        const auto rank = it.value().at("rank").get<unsigned char>();
        if (groups[index] != rank) { groups[index] = rank; changed = true; }
    }
    if (changed) mode->UpdateTribeData(native.PassByValue());
}

void ReportOwnership(const Json& tribe, int local, FTribeData& native)
{
    const auto& government = native.TribeGovernmentField();
    Json settings{{"dino_ownership",government.TribeGovern_DinoOwnership},
                  {"dino_taming",government.TribeGovern_DinoTaming},
                  {"structure_ownership",government.TribeGovern_StructureOwnership},
                  {"dino_unclaim_admin_only",government.TribeGovern_DinoUnclaimAdminOnly}};
    if (const auto it = ownership_reports.find(local); it != ownership_reports.end() && it->second == settings) return;
    ownership_reports[local] = settings;
    Queue("ownership", {{"tribe",tribe.at("id")},{"local_id",local},{"settings",settings}},
          [local,settings](int status, const Json&) {
              if (status != 200 && ownership_reports.contains(local) && ownership_reports.at(local) == settings)
                  ownership_reports.erase(local);
          });
}

void ReconcileOfflineRemovals()
{
    auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
    if (!mode) return;
    for (const auto& tribe : tribes) {
        if (tribe.at("local_id").is_null() || HasJoin(tribe.at("id"))) continue;
        const auto local = tribe.at("local_id").get<int>();
        if (conflicts.contains(local) || HasEdit(local)) continue;
        NativeStruct<FTribeData> native;
        if (!mode->GetOrLoadTribeData(local,native.get(),ETribeDataExclude::TribeLog)) continue;
        ReportOwnership(tribe, local, *native.get());
        std::set<unsigned int> members;
        for (const auto& player : tribe.at("roster").at("members"))
            members.insert(player.at("survivor").get<unsigned int>());
        std::vector<unsigned int> removals;
        for (const auto sid : native.get()->MembersPlayerDataIDField()) {
            // A different local owner is a migration conflict, never an automatic kick.
            if (!members.contains(sid)) {
                if (sid == native.get()->OwnerPlayerDataIDField()) {
                    conflicts.insert(local);
                    WarnOnce("Local tribe has an owner outside its shared roster. Review its binding.");
                    break;
                }
                removals.push_back(sid);
            }
        }
        if (conflicts.contains(local) || HasEdit(local)) continue;
        Applying scope;
        for (const auto sid : removals) mode->RemovePlayerFromTribe(local,sid,false);
    }
}

void Tick(float)
{
    static auto last = Clock::time_point{};
    auto now = Clock::now();
    if (now - last < std::chrono::seconds(2)) return;
    last = now;
    std::deque<Result> ready;
    {
        std::scoped_lock lock(io_mutex);
        ready.swap(results);
    }
    for (auto& item : ready) {
        try { item.done(item.status,item.data); }
        catch (const std::exception& err) { WarnOnce(std::string("Response error: ") + err.what()); }
    }
    if (!fetch_pending) {
        fetch_pending = true;
        Queue("snapshot",Json::object(),[](int status, const Json& body) {
            fetch_pending = false;
            healthy = status == 200 && body.value("protocol", 0) == 2;
            if (status == 200 && !healthy) WarnOnce("Upgrade the roster service before using this Cluster Tribes build.");
            if (healthy) {
                tribes = body.at("tribes");
                for (const auto& tribe : tribes) {
                    auto mismatches = tribe.value("ownership_mismatches", Json::array());
                    if (!mismatches.empty()) WarnOnce("Tribe ownership settings differ for shared tribe " +
                        tribe.at("id").dump() + " on maps " + mismatches.dump() + ".");
                }
            }
        });
    }
    try { PumpJournal(); }
    catch (const std::exception& err) { WarnOnce(std::string("Tribe journal dispatch: ") + err.what()); }
    if (paused || !healthy || AsaApi::GetApiUtils().GetStatus() != AsaApi::ServerStatus::Ready) return;
    auto* world = AsaApi::GetApiUtils().GetWorld();
    if (!world) return;
    try { ReconcileOfflineRemovals(); }
    catch (const std::exception& err) { WarnOnce(std::string("Offline reconciliation needs review: ") + err.what()); }
    for (auto weak : world->PlayerControllerListField()) {
        try { ApplyPlayer(static_cast<AShooterPlayerController*>(weak.Get())); }
        catch (const std::exception& err) { WarnOnce(std::string("Reconciliation paused for player: ") + err.what()); }
    }
}

Json ReadLocal(int local, const Json& prior)
{
    NativeStruct<FTribeData> native;
    auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
    if (!mode || !mode->GetOrLoadTribeData(local, native.get(), ETribeDataExclude::TribeNone))
        throw std::runtime_error("linked tribe data unavailable");
    return ReadNative(*native.get(), prior);
}

void Edit(int local, const std::string& actor, const std::function<void()>& original)
{
    const auto* current = ByLocal(local);
    if (applying) { original(); return; }
    if (HasEdit(local) || conflicts.contains(local) || (current && (!healthy || paused || HasJoin(current->at("id"))))) return;
    if (!current) { original(); return; }
    if (!ValidAccount(actor) || !current->at("roster").at("members").contains(actor)) return;
    const auto key = EditKey(local);
    try {
        const auto& base = current->at("roster");
        const auto before = ReadLocal(local, base);
        Json work{{"action","editing"},{"before",before},{"base",base},{"data",{{"tribe",current->at("id")},{"local_id",local},
                   {"revision",current->at("revision")},{"event",EventId()},{"actor",actor},{"rebase",true}}}};
        journal.Put(key, work);
        {
            Applying internal;
            original();
        }
        auto proposed = NativeDelta(base, before, ReadLocal(local, base));
        if (proposed == base) {
            journal.Erase(key);
            return;
        }
        work["action"] = "commit";
        work["data"]["roster"] = std::move(proposed);
        work.erase("before");
        work.erase("base");
        journal.Put(key, std::move(work));
    } catch (const std::exception& err) {
        Log::GetLog()->warn("Local tribe {} edit requires review: {}", local, err.what());
    }
}

std::string Actor(AShooterPlayerState* state)
{
    return Account(static_cast<AShooterPlayerController*>(state->GetPlayerController()));
}

bool MayManage(AShooterPlayerState* state, const std::string& actor, bool owner_only)
{
    const auto* tribe = ByLocal(state->GetTribeId());
    if (applying || !tribe) return true;
    const auto& members = tribe->at("roster").at("members");
    return members.contains(actor) && (members.at(actor).at("role") == "owner" ||
                                       (!owner_only && members.at(actor).at("role") == "admin"));
}

#define EDIT_HOOK(symbol, parameter) \
    DECLARE_HOOK(symbol, void, AShooterPlayerState*, parameter); \
    void Hook_##symbol(AShooterPlayerState* self, parameter value) { \
        const auto actor = Actor(self); \
        if (MayManage(self, actor, true)) Edit(self->GetTribeId(), actor, [&] { symbol##_original(self, value); }); \
    }
EDIT_HOOK(TribeRename, const FString*)
EDIT_HOOK(TribePromote, int)
EDIT_HOOK(TribeDemote, int)
EDIT_HOOK(TribeOwner, int)
EDIT_HOOK(TribeAddRank, const FString&)
EDIT_HOOK(TribeRemoveRank, int)
#undef EDIT_HOOK

DECLARE_HOOK(TribeRankSettings, void, AShooterPlayerState*, int, FTribeRankGroup*);
void Hook_TribeRankSettings(AShooterPlayerState* self, int index, FTribeRankGroup* value)
{
    bool passed_to_native = false;
    const auto actor = Actor(self);
    if (MayManage(self, actor, true)) Edit(self->GetTribeId(), actor, [&] {
        passed_to_native = true;
        TribeRankSettings_original(self,index,value);
    });
    // The by-value native call owns the argument contents. Match its cleanup if we reject the edit.
    if (!passed_to_native && value) FTribeRankGroup::StaticStruct()->DestroyStruct(value, 1);
}

DECLARE_HOOK(TribeMemberRank, void, AShooterPlayerState*, int, int);
void Hook_TribeMemberRank(AShooterPlayerState* self, int index, int value)
{
    const auto actor = Actor(self);
    if (!MayManage(self, actor, false)) return;
    const auto* tribe = ByLocal(self->GetTribeId());
    if (!applying && tribe && !MayManage(self, actor, true)) {
        const auto& ids = self->MyTribeDataField().MembersPlayerDataIDField();
        if (!ids.IsValidIndex(index)) return;
        bool regular = false;
        for (const auto& member : tribe->at("roster").at("members")) {
            if (member.at("survivor") == ids[index]) regular = member.at("role") == "member";
        }
        if (!regular) return;
    }
    Edit(self->GetTribeId(), actor, [&] { TribeMemberRank_original(self,index,value); });
}

void Remove(AShooterPlayerState* self, int index, const std::function<void()>& original)
{
    const auto* tribe = ByLocal(self->GetTribeId());
    if (applying || !tribe) { original(); return; }
    const auto actor = Actor(self);
    std::string victim = actor;
    if (index >= 0) {
        const auto& ids = self->MyTribeDataField().MembersPlayerDataIDField();
        if (!ids.IsValidIndex(index)) return;
        const auto sid = ids[index];
        for (auto it = tribe->at("roster").at("members").begin(); it != tribe->at("roster").at("members").end(); ++it) {
            if (it.value().at("survivor") == sid) { victim = it.key(); break; }
        }
        if (victim == actor) return;
    }
    const auto& members = tribe->at("roster").at("members");
    if (!members.contains(victim) || members.at(victim).at("role") == "owner") return;
    if (index >= 0 && !MayManage(self, actor, members.at(victim).at("role") != "member")) return;
    Edit(self->GetTribeId(), actor, original);
}

DECLARE_HOOK(TribeLeave, void, AShooterPlayerState*);
void Hook_TribeLeave(AShooterPlayerState* self)
{
    Remove(self,-1,[self]{TribeLeave_original(self);});
}

DECLARE_HOOK(TribeKick, void, AShooterPlayerState*, int);
void Hook_TribeKick(AShooterPlayerState* self, int index)
{
    if (index >= 0) Remove(self,index,[self,index]{TribeKick_original(self,index);});
}

DECLARE_HOOK(TribeInvite, bool, AShooterPlayerState*, const FTribeData*, bool, bool, bool, APlayerController*);
bool Hook_TribeInvite(AShooterPlayerState* self, const FTribeData* tribe, bool merge, bool force, bool invite, APlayerController* inviter)
{
    if (applying || !tribe) return TribeInvite_original(self,tribe,merge,force,invite,inviter);
    const auto* linked = ByLocal(const_cast<FTribeData*>(tribe)->TribeIDField());
    if (!linked) {
        if (ByLocal(self->GetTribeId())) return false;
        return TribeInvite_original(self,tribe,merge,force,invite,inviter);
    }
    if (paused || !healthy || !invite || merge || self->GetTribeId()!=0 || !inviter || ForAccount(Actor(self))
        || HasJoin(linked->at("id")) || HasEdit(linked->at("local_id")) || conflicts.contains(linked->at("local_id"))) return false;
    auto actor = Account(static_cast<AShooterPlayerController*>(inviter));
    const auto& members = linked->at("roster").at("members");
    if (!members.contains(actor) || members.at(actor).at("role")=="member") return false;
    bool joined = false;
    Edit(linked->at("local_id"), actor, [&] { joined = TribeInvite_original(self,tribe,merge,force,invite,inviter); });
    return joined;
}

DECLARE_HOOK(TribeNew, void, AShooterPlayerState*, FString*, FTribeGovernment*);
void Hook_TribeNew(AShooterPlayerState* self, FString* name, FTribeGovernment* govt)
{
    if (applying) { TribeNew_original(self,name,govt); return; }
    if (paused || !healthy || self->GetTribeId()!=0 || ForAccount(Actor(self))) return;
    TribeNew_original(self,name,govt);
    const int local = self->GetTribeId();
    if (local <= 0) return;
    try {
        auto roster = ReadNative(self->MyTribeDataField());
        journal.Put(EditKey(local), {{"action","seed"},{"data",{{"local_id",local},
                    {"roster",std::move(roster)},{"event",EventId()}}}});
    } catch (const std::exception&) { conflicts.insert(local); }
}

void Status(AShooterPlayerController* pc, FString*, int, int)
{
    const auto* t = ForAccount(Account(pc));
    const auto info = t ? t->at("roster").at("name").get<std::string>() : std::string("no cluster tribe");
    auto msg = FString::FromStringUTF8(info + (paused ? " (paused)" : healthy ? " (online)" : " (database unavailable)") +
        (t && !t->value("ownership_mismatches", Json::array()).empty() ? " - ownership settings differ across maps" : ""));
    AsaApi::GetApiUtils().SendChatMessage(pc,L"Cluster Tribes",L"{}",*msg);
}

void Admin(RCONClientConnection* client, RCONPacket* packet, UWorld*)
{
    std::istringstream args(packet->Body.ToString());
    std::string invocation, operation;
    args >> invocation >> operation;
    std::string response;
    try {
    if (operation == "pause") { paused = true; response = "Paused."; }
    else if (operation == "resume") { paused = false; response = "Resumed."; }
    else if (operation == "retry" || operation == "discard" || operation == "recoveredit") {
        int local=0;
        if (!(args >> local) || local<=0) response = "Supply a local tribe ID.";
        else {
            const auto key = EditKey(local);
            const auto& entries = journal.Entries();
            if (in_flight.contains(key)) response = "The edit is still in flight.";
            else if ((operation == "discard" || operation == "recoveredit") && !paused)
                response = "Pause synchronization and review the local edit first.";
            else if (operation == "recoveredit") {
                if (!entries.contains(key) || entries.at(key).at("action") != "editing")
                    response = "No edit was interrupted during a native call for this tribe.";
                else {
                    auto work = entries.at(key);
                    const auto& base = work.at("base");
                    const auto* linked = ByLocal(local);
                    if (!healthy || !linked || linked->at("id") != work.at("data").at("tribe"))
                        response = "Verify the shared map binding before recovering this edit.";
                    else {
                        auto proposed = NativeDelta(base, work.at("before"), ReadLocal(local, base));
                        if (proposed == base) {
                            journal.Erase(key);
                            response = "The local tribe shows no pending change.";
                        } else {
                            work["action"] = "commit";
                            work["data"]["roster"] = std::move(proposed);
                            work.erase("before");
                            work.erase("base");
                            journal.Put(key, std::move(work));
                            response = "Recovered local edit queued for review by the roster service.";
                        }
                    }
                }
            }
            else if (operation == "discard") {
                journal.Erase(key);
                conflicts.erase(local);
                healthy = false;
                response = "Local journal entry discarded. The shared roster will be reapplied.";
            } else if (entries.contains(key) && entries.at(key).at("action") == "editing") {
                response = "Edit interrupted during the native call. Review the local tribe, then use recoveredit or discard while paused.";
            } else if (entries.contains(key)) {
                auto work = entries.at(key);
                work.erase("blocked");
                journal.Put(key, std::move(work));
                response = "Saved edit queued for retry.";
            } else {
                conflicts.erase(local);
                sticky_warnings.clear();
                response = "Conflict cleared for recheck.";
            }
        }
    } else if (operation == "retryjoin" || operation == "release") {
        std::int64_t id=0;
        if (!(args >> id) || id<=0) response = "Supply a shared tribe ID.";
        else {
            const auto key = JoinKey(id);
            const auto& entries = journal.Entries();
            if (in_flight.contains(key)) response = "The reservation request is still in flight.";
            else if (operation == "retryjoin") {
                if (!entries.contains(key) || entries.at(key).at("action") == "creating")
                    response = "Review the map, then link an existing tribe or release an unused reservation.";
                else {
                    auto work = entries.at(key);
                    work.erase("blocked");
                    journal.Put(key, std::move(work));
                    response = "Saved join request queued for retry.";
                }
            } else if (!paused || !healthy) response = "Release requires paused synchronization and a connected roster service.";
            else if (entries.contains(key) && entries.at(key).at("action") == "bind")
                response = "A native tribe ID is saved. Use retryjoin or link that local tribe.";
            else {
                journal.Put(key, {{"action","release"},{"data",{{"tribe",id}}}});
                response = "Release requested. Check status before resuming synchronization.";
            }
        }
    } else if (operation == "prepare") {
        std::int64_t id=0;
        if (!paused || !healthy) response="Preparation requires paused synchronization and a connected database.";
        else if (!(args >> id) || id<=0) response="Usage: ClusterTribes.Admin prepare <shared ID>";
        else {
            const auto tribe = std::find_if(tribes.begin(), tribes.end(), [id](const Json& t) { return t.at("id")==id; });
            if (tribe==tribes.end() || !tribe->at("local_id").is_null() || tribe->at("pending").get<bool>() || HasJoin(id)) {
                response="Shared tribe has a local binding, a pending reservation, or does not exist.";
            } else {
                const auto& roster=tribe->at("roster");
                const auto& members=roster.at("members");
                auto owner=members.begin();
                while (owner!=members.end() && owner.value().at("role")!="owner") ++owner;
                if (owner==members.end()) response="Shared tribe has no owner.";
                else {
                    PrepareDestination(id, owner.key(), false);
                    response="Destination preparation submitted.";
                }
            }
        }
    } else if (operation == "preview" || operation == "link") {
        std::int64_t cluster=0;
        int local=0;
        if (!(args >> cluster >> local) || cluster<=0 || local<=0) response="Usage: ClusterTribes.Admin preview|link <shared ID> <local ID>";
        else {
            NativeStruct<FTribeData> native;
            if (!AsaApi::GetApiUtils().GetShooterGameMode()->GetOrLoadTribeData(local,native.get(),ETribeDataExclude::TribeLog))
                response="Local tribe not found.";
            else if (ByLocal(local) && ByLocal(local)->at("id") != cluster) response="Local tribe is already linked elsewhere.";
            else if (operation=="preview") {
                response = "Proposed link in "+map_id+" from "+std::to_string(local)+" to "+std::to_string(cluster)
                    +". Local member count: "+std::to_string(native.get()->MembersPlayerDataIDField().Num())+".";
            } else if (!paused) response = "Pause synchronization before explicitly linking an existing tribe.";
            else {
                const auto key = JoinKey(cluster);
                const auto& entries = journal.Entries();
                if (in_flight.contains(key)) response = "A join request is in flight.";
                else if (entries.contains(key) && entries.at(key).at("action") == "bind" &&
                         entries.at(key).at("data").at("local_id") != local)
                    response = "This reservation already recorded a different native tribe ID.";
                else {
                    journal.Put(key, {{"action","bind"},{"data",{{"tribe",cluster},{"local_id",local}}}});
                    response = "Link queued. Check the plugin log or status for the result.";
                }
            }
        }
    } else {
        response = paused ? "Sync paused" : healthy ? "Sync active" : "Roster database unavailable";
        response += "; transport=" + std::string(healthy ? "connected" : "disconnected") +
                    "; map=" + map_id + "; shared tribes=" + std::to_string(tribes.size());
        for (const auto& tribe : tribes) {
            response += "; tribe " + tribe.at("id").dump() + " revision " + tribe.at("revision").dump()
                + " local " + tribe.at("local_id").dump();
            const auto mismatches = tribe.value("ownership_mismatches", Json::array());
            if (!mismatches.empty()) response += " ownership differs on " + mismatches.dump();
        }
        for (auto it = journal.Entries().begin(); it != journal.Entries().end(); ++it)
            response += "; " + it.key() + " " + it.value().at("action").get<std::string>() +
                        (it.value().value("blocked",false) ? " (review)" : "");
    }
    } catch (const std::exception& err) {
        Log::GetLog()->warn("Cluster Tribes admin command failed: {}", err.what());
        response = "Admin request failed. Check the plugin log.";
    }
    auto msg=FString::FromStringUTF8(response);
    client->SendMessageW(packet->Id,0,&msg);
}

#define HOOKS(X) \
 X(TribeRename, "AShooterPlayerState.ServerRequestRenameTribe_Implementation(FString&)") \
 X(TribePromote, "AShooterPlayerState.ServerRequestPromotePlayerInMyTribe_Implementation(int)") \
 X(TribeDemote, "AShooterPlayerState.ServerRequestDemotePlayerInMyTribe_Implementation(int)") \
 X(TribeOwner, "AShooterPlayerState.ServerRequestTransferOwnershipInMyTribe_Implementation(int)") \
 X(TribeAddRank, "AShooterPlayerState.ServerTribeRequestAddRankGroup_Implementation(FString&)") \
 X(TribeRemoveRank, "AShooterPlayerState.ServerTribeRequestRemoveRankGroup_Implementation(int)") \
 X(TribeRankSettings, "AShooterPlayerState.ServerTribeRequestApplyRankGroupSettings_Implementation(int,FTribeRankGroup)") \
 X(TribeMemberRank, "AShooterPlayerState.ServerRequestSetTribeMemberGroupRank_Implementation(int,int)") \
 X(TribeLeave, "AShooterPlayerState.ServerRequestLeaveTribe_Implementation()") \
 X(TribeKick, "AShooterPlayerState.ServerRequestRemovePlayerIndexFromMyTribe_Implementation(int)") \
 X(TribeInvite, "AShooterPlayerState.AddToTribe(FTribeData&,bool,bool,bool,APlayerController*)") \
 X(TribeNew, "AShooterPlayerState.ServerRequestCreateNewTribe_Implementation(FString&,FTribeGovernment)")
bool initialized = false;
}

extern "C" __declspec(dllexport) void Plugin_Init()
{
    Log::Get().Init("ClusterTribes");
    try {
        auto path = AsaApi::Tools::GetCurrentDir() + "/ArkApi/Plugins/ClusterTribes/config.json";
        std::ifstream stream(path);
        Json config;
        stream >> config;
        map_id=config.at("map").get<std::string>();
        token=config.at("token").get<std::string>();
        service_port=config.at("port").get<unsigned short>();
        if (map_id.empty() || map_id.size()>48 || map_id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-")!=std::string::npos ||
            token.size()<32 || token.find_first_not_of("0123456789abcdef")!=std::string::npos || service_port==0)
            throw std::runtime_error("invalid loopback service settings");
        journal.Open(std::filesystem::path(path).parent_path() / "roster-journal.json");
        bool hooked = true;
#define SET(symbol,key) hooked = AsaApi::GetHooks().SetHook(key,Hook_##symbol,&symbol##_original) && hooked;
        HOOKS(SET)
#undef SET
        if (!hooked) {
#define CLEAR(symbol,key) if (symbol##_original) AsaApi::GetHooks().DisableHook(key,Hook_##symbol);
            HOOKS(CLEAR)
#undef CLEAR
            throw std::runtime_error("one or more native tribe hooks failed");
        }
        paused=config.value("paused",true);
        shutdown=false;
        worker=std::thread(Network);
        AsaApi::GetCommands().AddOnTickCallback(plugin_id,Tick);
        AsaApi::GetCommands().AddChatCommand(status_command,Status);
        AsaApi::GetCommands().AddRconCommand(admin_command,Admin);
        initialized=true;
        Log::GetLog()->info("Cluster Tribes loaded for private map {}.",map_id);
    } catch (const std::exception& err) {
        Log::GetLog()->error("Cluster Tribes initialization stopped: {}",err.what());
    }
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
    if (!initialized) return;
    AsaApi::GetCommands().RemoveOnTickCallback(plugin_id);
    AsaApi::GetCommands().RemoveChatCommand(status_command);
    AsaApi::GetCommands().RemoveRconCommand(admin_command);
#define CLEAR(symbol,key) AsaApi::GetHooks().DisableHook(key,Hook_##symbol);
    HOOKS(CLEAR)
#undef CLEAR
    {
        std::scoped_lock lock(io_mutex);
        shutdown=true;
        requests.clear();
    }
    io_ready.notify_one();
    if (worker.joinable()) worker.join();
    results.clear();
    in_flight.clear();
    ownership_reports.clear();
    fetch_pending=false;
    healthy=false;
    initialized=false;
}
