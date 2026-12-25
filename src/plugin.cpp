#include "API/ARK/Ark.h"
#include "API/UE/Containers/ScriptArray.h"
#include "json.hpp"

#include "transport.hpp"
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
std::set<std::int64_t> pending;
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
    Applying() { applying = true; }
    ~Applying() { applying = false; }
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

void Commit(const Json& tribe, Json roster, const std::string& actor)
{
    const int local = tribe.at("local_id");
    const std::int64_t id = tribe.at("id");
    if (roster == tribe.at("roster")) return;
    pending.insert(id);
    Queue("commit", {{"tribe",id},{"revision",tribe.at("revision")},{"roster",std::move(roster)},
                     {"actor",actor},{"event",EventId()}},
        [local,id](int status, const Json&) {
            pending.erase(id);
            if (status != 200) {
                healthy = status == 409;
                conflicts.insert(local);
                Log::GetLog()->warn("Local tribe {} requires review after a roster change (status {}).", local, status);
            }
            else healthy = false; // Wait for a fresh snapshot before allowing another edit.
        });
}

void PrepareDestination(std::int64_t id, const std::string& eos, const std::string& label,
                        bool require_player)
{
    if (!pending.insert(id).second) return;
    Queue("reserve", {{"tribe",id},{"account",eos}}, [id,eos,label,require_player](int status, const Json& result) {
        if (status != 200) {
            pending.erase(id);
            Log::GetLog()->warn("Destination reservation for tribe {} returned {}.",id,status);
            return;
        }
        if (require_player) {
            auto* pc = Find(eos);
            if (paused || !pc || !pc->GetPlayerCharacter() || !pc->GetShooterPlayerState() ||
                pc->GetShooterPlayerState()->GetTribeId() != 0) {
                pending.erase(id);
                WarnOnce("A destination reservation needs review after a disconnect or membership change.");
                return;
            }
        } else if (!paused) {
            pending.erase(id);
            WarnOnce("A manual destination reservation requires synchronization to remain paused.");
            return;
        }
        Applying scope;
        auto name = FString::FromStringUTF8(label);
        const int local = AsaApi::GetApiUtils().GetShooterGameMode()->ForceCreateTribe(&name, 0);
        if (local <= 0) {
            pending.erase(id);
            WarnOnce("Native tribe creation returned no ID. Reservation requires review.");
            return;
        }
        Queue("bind", {{"tribe",id},{"local_id",local},{"reservation",result.at("reservation")}},
            [id,local](int bound, const Json&) {
                pending.erase(id);
                healthy = false;
                Log::GetLog()->info("Destination binding for cluster tribe {} to local tribe {} returned {}.",id,local,bound);
                if (bound != 200) conflicts.insert(local);
            });
    });
}

void ApplyPlayer(AShooterPlayerController* pc)
{
    if (!pc || !pc->GetPlayerCharacter()) return;
    auto* ps = pc->GetShooterPlayerState();
    const auto eos = Account(pc);
    if (!ps || !ValidAccount(eos)) return;
    const auto current = ps->GetTribeId();
    if (conflicts.contains(current)) return;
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
    if (pending.contains(id)) return;
    const auto& roster = desired->at("roster");
    if (roster.at("members").at(eos).at("survivor") != player) {
        WarnOnce("Authenticated account has a different survivor ID; local membership requires review.");
        return;
    }
    if (desired->at("local_id").is_null()) {
        if (current != 0 || desired->at("pending").get<bool>()) return;
        PrepareDestination(id, eos, roster.at("name").get<std::string>(), true);
        return;
    }
    const int local = desired->at("local_id");
    if (current != 0 && current != local) {
        WarnOnce("A player already belongs to a different local tribe; leaving local membership in place.");
        return;
    }
    if (conflicts.contains(local)) return;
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

void ReconcileOfflineRemovals()
{
    auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
    if (!mode) return;
    for (const auto& tribe : tribes) {
        if (tribe.at("local_id").is_null() || pending.contains(tribe.at("id").get<std::int64_t>())) continue;
        const auto local = tribe.at("local_id").get<int>();
        if (conflicts.contains(local)) continue;
        NativeStruct<FTribeData> native;
        if (!mode->GetOrLoadTribeData(local,native.get(),ETribeDataExclude::TribeLog)) continue;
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
        if (conflicts.contains(local)) continue;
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
            healthy = status == 200;
            if (healthy) tribes = body.at("tribes");
        });
    }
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

bool CanEdit(AShooterPlayerState* state)
{
    if (applying) return true;
    const auto* t = ByLocal(state->GetTribeId());
    return healthy && (!t || (!paused && !pending.contains(t->at("id").get<std::int64_t>())
                  && !conflicts.contains(state->GetTribeId())));
}

void Propagate(int local, const std::string& actor)
{
    const auto* current = ByLocal(local);
    if (!current || applying || !healthy || paused || conflicts.contains(local)) return;
    try {
        NativeStruct<FTribeData> native;
        auto* mode = AsaApi::GetApiUtils().GetShooterGameMode();
        if (mode->GetOrLoadTribeData(local,native.get(),ETribeDataExclude::TribeNone)) {
            auto roster = ReadNative(*native.get(),current->at("roster"));
            // A destination's local list can be sparse. Leave/kick is handled from an explicit member ID.
            for (auto it = current->at("roster").at("members").begin(); it != current->at("roster").at("members").end(); ++it) {
                if (!roster["members"].contains(it.key())) roster["members"][it.key()] = it.value();
            }
            Commit(*current,std::move(roster),actor);
        }
    } catch (const std::exception& err) {
        conflicts.insert(local);
        WarnOnce(std::string("Native tribe edit needs review: ") + err.what());
    }
}

std::string Actor(AShooterPlayerState* state)
{
    return Account(static_cast<AShooterPlayerController*>(state->GetPlayerController()));
}

#define EDIT_HOOK(symbol, parameter, argument, key) \
    DECLARE_HOOK(symbol, void, AShooterPlayerState*, parameter); \
    void Hook_##symbol(AShooterPlayerState* self, parameter value) { \
        if (!CanEdit(self)) return; const int local = self->GetTribeId(); \
        symbol##_original(self, argument); \
        if (!applying) Propagate(local,Actor(self)); \
    }
EDIT_HOOK(TribeRename, const FString*, value, rename)
EDIT_HOOK(TribePromote, int, value, promote)
EDIT_HOOK(TribeDemote, int, value, demote)
EDIT_HOOK(TribeOwner, int, value, owner)
EDIT_HOOK(TribeAddRank, const FString&, value, addrank)
EDIT_HOOK(TribeRemoveRank, int, value, removerank)
#undef EDIT_HOOK

#define RANK_HOOK(symbol, parameter) \
    DECLARE_HOOK(symbol, void, AShooterPlayerState*, int, parameter); \
    void Hook_##symbol(AShooterPlayerState* self, int index, parameter value) { \
        if (!CanEdit(self)) return; const int local = self->GetTribeId(); \
        symbol##_original(self,index,value); \
        if (!applying) Propagate(local,Actor(self)); \
    }
RANK_HOOK(TribeRankSettings, FTribeRankGroup*)
RANK_HOOK(TribeMemberRank, int)
#undef RANK_HOOK

void Remove(AShooterPlayerState* self, int index, const std::function<void()>& original)
{
    if (applying || !ByLocal(self->GetTribeId())) { original(); return; }
    if (!CanEdit(self)) return;
    const int local = self->GetTribeId();
    const auto actor = Actor(self);
    const auto& ids = self->MyTribeDataField().MembersPlayerDataIDField();
    const auto* tribe = ByLocal(local);
    auto roster = tribe->at("roster");
    std::string victim = actor;
    if (index >= 0) {
        if (!ids.IsValidIndex(index)) return;
        victim = AccountFor(ids[index]);
    }
    if (!ValidAccount(victim) || !roster["members"].contains(victim) ||
        roster["members"][victim]["role"] == "owner") return;
    original();
    NativeStruct<FTribeData> after;
    if (!AsaApi::GetApiUtils().GetShooterGameMode()->GetOrLoadTribeData(local,after.get(),ETribeDataExclude::TribeNone)
        || after.get()->MembersPlayerDataIDField().Contains(roster["members"][victim]["survivor"].get<unsigned int>())) return;
    roster["members"].erase(victim);
    Commit(*tribe,std::move(roster),actor);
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
        || pending.contains(linked->at("id").get<std::int64_t>()) || conflicts.contains(linked->at("local_id"))) return false;
    auto actor = Account(static_cast<AShooterPlayerController*>(inviter));
    const auto& members = linked->at("roster").at("members");
    if (!members.contains(actor) || members.at(actor).at("role")=="member") return false;
    const bool joined = TribeInvite_original(self,tribe,merge,force,invite,inviter);
    if (joined) Propagate(linked->at("local_id"),actor);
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
        Queue("seed",{{"local_id",local},{"roster",roster}},[local](int code,const Json&) {
            healthy = false;
            if (code != 200) conflicts.insert(local);
        });
    } catch (const std::exception&) { conflicts.insert(local); }
}

void Status(AShooterPlayerController* pc, FString*, int, int)
{
    const auto* t = ForAccount(Account(pc));
    const auto info = t ? t->at("roster").at("name").get<std::string>() : std::string("no cluster tribe");
    auto msg = FString::FromStringUTF8(info + (paused ? " (paused)" : healthy ? " (online)" : " (database unavailable)"));
    AsaApi::GetApiUtils().SendChatMessage(pc,L"Cluster Tribes",L"{}",*msg);
}

void Admin(RCONClientConnection* client, RCONPacket* packet, UWorld*)
{
    std::istringstream args(packet->Body.ToString());
    std::string invocation, operation;
    args >> invocation >> operation;
    std::string response;
    if (operation == "pause") { paused = true; response = "Paused."; }
    else if (operation == "resume") { paused = false; response = "Resumed."; }
    else if (operation == "retry") {
        int local=0;
        if (!(args >> local) || local<=0) response = "Usage: ClusterTribes.Admin retry <local tribe ID>";
        else { conflicts.erase(local); sticky_warnings.clear(); response = "Conflict cleared for recheck."; }
    } else if (operation == "prepare") {
        std::int64_t id=0;
        if (!paused || !healthy) response="Preparation requires paused synchronization and a connected database.";
        else if (!(args >> id) || id<=0) response="Usage: ClusterTribes.Admin prepare <shared ID>";
        else {
            const auto tribe = std::find_if(tribes.begin(), tribes.end(), [id](const Json& t) { return t.at("id")==id; });
            if (tribe==tribes.end() || !tribe->at("local_id").is_null() || tribe->at("pending").get<bool>()) {
                response="Shared tribe has a local binding, a pending reservation, or does not exist.";
            } else {
                const auto& roster=tribe->at("roster");
                const auto& members=roster.at("members");
                auto owner=members.begin();
                while (owner!=members.end() && owner.value().at("role")!="owner") ++owner;
                if (owner==members.end()) response="Shared tribe has no owner.";
                else {
                    PrepareDestination(id, owner.key(), roster.at("name").get<std::string>(), false);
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
                Queue("bind",{{"tribe",cluster},{"local_id",local}},[local](int code,const Json&) {
                    Log::GetLog()->info("Explicit link for local tribe {} returned {}.",local,code);
                });
                response = "Link submitted. Check the plugin log for the result.";
            }
        }
    } else {
        response = paused ? "Sync paused" : healthy ? "Sync active" : "Roster database unavailable";
        response += "; transport=" + std::string(healthy ? "connected" : "disconnected") +
                    "; map=" + map_id + "; shared tribes=" + std::to_string(tribes.size());
        for (const auto& tribe : tribes) {
            response += "; tribe " + tribe.at("id").dump() + " revision " + tribe.at("revision").dump()
                + " local " + tribe.at("local_id").dump();
        }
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
    initialized=false;
}
