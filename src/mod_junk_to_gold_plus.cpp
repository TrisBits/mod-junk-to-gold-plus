#include "Bag.h"
#include "Chat.h"
#include "Config.h"
#include "Player.h"
#include "ScriptMgr.h"

#include <algorithm>
#include <map>
#include <set>
#include <vector>

namespace
{
    static char const* const ITEM_LINK_MULTIPLE = "|cff9d9d9d|Hitem:{}::::::::{}:::::|h[{}]|h|rx{}";
    static char const* const ITEM_LINK_SINGLE = "|cff9d9d9d|Hitem:{}::::::::{}:::::|h[{}]|h|r";

    static char const* const SOLD_FOR_COPPER = "{} sold for {} copper.";
    static char const* const SOLD_FOR_SILVER_COPPER = "{} sold for {} silver and {} copper.";
    static char const* const SOLD_FOR_SILVER = "{} sold for {} silver.";
    static char const* const SOLD_FOR_GOLD_SILVER_COPPER = "{} sold for {} gold, {} silver and {} copper.";
    static char const* const SOLD_FOR_GOLD_COPPER = "{} sold for {} gold and {} copper.";
    static char const* const SOLD_FOR_GOLD_SILVER = "{} sold for {} gold and {} silver.";
    static char const* const SOLD_FOR_GOLD = "{} sold for {} gold.";

    // Conversion batches per player: looted junk accumulates for this long, then converts at once.
    // Spreads the money/chat/packet work over ticks instead of bursting it inside one loot event.
    static constexpr uint32 PROCESS_INTERVAL_MS = 1000;

    // Cap per drain cycle: a big backlog (login sweep, junk-heavy kill) trickles out over
    // successive cycles instead of bursting money, chat packets and item removals in one tick.
    static constexpr size_t CONVERSION_BATCH_SIZE = 10;
}

class JunkToGoldPlus : public PlayerScript
{
public:
    JunkToGoldPlus() : PlayerScript("JunkToGoldPlus") {}

    void OnPlayerLootItem(Player* player, Item* item, uint32 count, ObjectGuid /*lootguid*/) override
    {
        if (!IsModuleEnabled())
        {
            return;
        }

        if (!item)
        {
            return;
        }

        ItemTemplate const* itemTemplate = item->GetTemplate();
        if (!itemTemplate)
        {
            return;
        }

        if (!IsJunkCandidate(player, itemTemplate))
        {
            return;
        }

        // Loot callbacks run while the loot pipeline is still resolving this drop. Mutating the
        // inventory here re-enters that machinery and wedges the world thread, so queue the item
        // and convert it on a later player update tick instead.
        _pendingJunk[player->GetGUID()].items.emplace_back(item->GetGUID(), count);
    }

    void OnPlayerUpdate(Player* player, uint32 p_time) override
    {
        if (IsModuleEnabled())
        {
            // One catch-up sweep per session: the loot hook only sees fresh pickups, so on the
            // player's first update tick, queue any junk already sitting in their containers.
            if (_sweptSessions.insert(player->GetGUID()).second)
            {
                QueueExistingJunk(player, _pendingJunk[player->GetGUID()].items);
            }
        }

        auto entry = _pendingJunk.find(player->GetGUID());
        if (entry == _pendingJunk.end())
        {
            return;
        }

        entry->second.elapsedMs += p_time;
        if (entry->second.elapsedMs < PROCESS_INTERVAL_MS)
        {
            return;
        }

        // Take at most one batch this cycle; the remainder stays queued (timer reset) and
        // converts on the next one. Erasing the taken prefix before converting keeps any
        // re-entrant loot from appending into the slice being processed.
        auto& pending = entry->second.items;
        size_t batchEnd = std::min(pending.size(), CONVERSION_BATCH_SIZE);

        std::vector<std::pair<ObjectGuid, uint32>> items;
        items.reserve(batchEnd);
        for (size_t i = 0; i < batchEnd; ++i)
        {
            items.push_back(std::move(pending[i]));
        }

        pending.erase(pending.begin(), pending.begin() + batchEnd);
        if (pending.empty())
        {
            _pendingJunk.erase(entry);
        }
        else
        {
            entry->second.elapsedMs = 0;
        }

        ConvertPending(player, items);
    }

    void OnPlayerLogout(Player* player) override
    {
        _pendingJunk.erase(player->GetGUID());
        _sweptSessions.erase(player->GetGUID());
    }

private:
    struct PendingJunk
    {
        std::vector<std::pair<ObjectGuid, uint32>> items;
        uint32 elapsedMs = 0;
    };

    // Keyed by player GUID, resolved at use time: a queued entry must survive the loot callback
    // and any teleport/logout in between without holding a dangling pointer.
    std::map<ObjectGuid, PendingJunk> _pendingJunk;

    // Characters that already ran their one catch-up sweep this session; erased on logout so
    // the next login sweeps again.
    std::set<ObjectGuid> _sweptSessions;

    static bool IsModuleEnabled()
    {
        // Cache once to avoid repeated config lookups in a frequent hook.
        static bool const enableModule = sConfigMgr->GetOption<bool>("JunkToGoldPlus.Enable", true);
        return enableModule;
    }

    static bool IsSaleChatEnabled()
    {
        // Cache once to avoid repeated config lookups in a frequent hook.
        static bool const enableSaleChat = sConfigMgr->GetOption<bool>("JunkToGoldPlus.EnableSaleChat", true);
        return enableSaleChat;
    }

    static bool IsAllowedForPlayerClass(Player* player, ItemTemplate const* itemTemplate)
    {
        // -1 means usable by all classes in item templates.
        if (itemTemplate->AllowableClass == -1)
        {
            return true;
        }

        uint32 playerClassMask = 1u << (player->getClass() - 1u);
        return (itemTemplate->AllowableClass & playerClassMask) != 0;
    }

    static bool CanPlayerUseItem(Player* player, ItemTemplate const* itemTemplate)
    {
        return player->CanUseItem(itemTemplate) == EQUIP_ERR_OK;
    }

    static ItemTemplate const* GetEquippedTemplate(Player* player, uint8 slot)
    {
        if (Item* equipped = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            return equipped->GetTemplate();
        }

        return nullptr;
    }

    static bool IsUpgradeForSlot(Player* player, ItemTemplate const* itemTemplate, uint8 slot)
    {
        ItemTemplate const* equippedTemplate = GetEquippedTemplate(player, slot);
        if (!equippedTemplate)
        {
            return true;
        }

        return itemTemplate->ItemLevel > equippedTemplate->ItemLevel;
    }

    static bool IsUpgradeForEitherSlot(Player* player, ItemTemplate const* itemTemplate, uint8 slotA, uint8 slotB)
    {
        return IsUpgradeForSlot(player, itemTemplate, slotA) || IsUpgradeForSlot(player, itemTemplate, slotB);
    }

    static bool ShouldKeepAsUpgrade(Player* player, ItemTemplate const* itemTemplate)
    {
        if (itemTemplate->Class != ITEM_CLASS_ARMOR && itemTemplate->Class != ITEM_CLASS_WEAPON)
        {
            return false;
        }

        if (!IsAllowedForPlayerClass(player, itemTemplate))
        {
            return false;
        }

        bool isUpgrade = false;

        switch (itemTemplate->InventoryType)
        {
            case INVTYPE_HEAD:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_HEAD);
                break;
            case INVTYPE_NECK:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_NECK);
                break;
            case INVTYPE_SHOULDERS:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_SHOULDERS);
                break;
            case INVTYPE_BODY:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_BODY);
                break;
            case INVTYPE_CHEST:
            case INVTYPE_ROBE:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_CHEST);
                break;
            case INVTYPE_WAIST:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_WAIST);
                break;
            case INVTYPE_LEGS:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_LEGS);
                break;
            case INVTYPE_FEET:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_FEET);
                break;
            case INVTYPE_WRISTS:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_WRISTS);
                break;
            case INVTYPE_HANDS:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_HANDS);
                break;
            case INVTYPE_FINGER:
                isUpgrade = IsUpgradeForEitherSlot(player, itemTemplate, EQUIPMENT_SLOT_FINGER1, EQUIPMENT_SLOT_FINGER2);
                break;
            case INVTYPE_TRINKET:
                isUpgrade = IsUpgradeForEitherSlot(player, itemTemplate, EQUIPMENT_SLOT_TRINKET1, EQUIPMENT_SLOT_TRINKET2);
                break;
            case INVTYPE_CLOAK:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_BACK);
                break;
            case INVTYPE_WEAPON:
                isUpgrade = IsUpgradeForEitherSlot(player, itemTemplate, EQUIPMENT_SLOT_MAINHAND, EQUIPMENT_SLOT_OFFHAND);
                break;
            case INVTYPE_2HWEAPON:
            case INVTYPE_WEAPONMAINHAND:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_MAINHAND);
                break;
            case INVTYPE_SHIELD:
            case INVTYPE_HOLDABLE:
            case INVTYPE_WEAPONOFFHAND:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_OFFHAND);
                break;
            case INVTYPE_RANGED:
            case INVTYPE_RANGEDRIGHT:
            case INVTYPE_THROWN:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_RANGED);
                break;
            case INVTYPE_RELIC:
                isUpgrade = IsUpgradeForSlot(player, itemTemplate, EQUIPMENT_SLOT_RANGED);
                break;
            default:
                return false;
        }

        if (!isUpgrade)
        {
            return false;
        }

        return CanPlayerUseItem(player, itemTemplate);
    }

    static bool IsQuestItem(ItemTemplate const* itemTemplate)
    {
        return itemTemplate->Class == ITEM_CLASS_QUEST || itemTemplate->StartQuest != 0;
    }

    // Single source of truth for "may this be converted": poor quality, no quest tie, and not
    // something the player should keep as a gear upgrade. Shared by the loot hook and the
    // catch-up sweep so both judge junk identically.
    static bool IsJunkCandidate(Player* player, ItemTemplate const* itemTemplate)
    {
        if (!itemTemplate || itemTemplate->Quality != ITEM_QUALITY_POOR)
        {
            return false;
        }

        if (IsQuestItem(itemTemplate))
        {
            return false;
        }

        if (ShouldKeepAsUpgrade(player, itemTemplate))
        {
            return false;
        }

        return !player->HasQuestForItem(itemTemplate->ItemId);
    }

    // Walk the carried backpack and bags (not equipment, keyring or bank) and queue anything
    // junk-shaped. Counts are read live; the drain re-validates by GUID before converting, so a
    // stack that moved, merged or shrank in the meantime is handled safely.
    static void QueueExistingJunk(Player* player, std::vector<std::pair<ObjectGuid, uint32>>& out)
    {
        auto queueIfJunk = [&](Item* item)
        {
            if (IsJunkCandidate(player, item->GetTemplate()))
            {
                out.emplace_back(item->GetGUID(), item->GetCount());
            }
        };

        // Backpack slots live in the main container, between equipment and keyring.
        for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        {
            if (Item* item = player->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
            {
                queueIfJunk(item);
            }
        }

        for (uint8 i = INVENTORY_SLOT_BAG_START; i < INVENTORY_SLOT_BAG_END; ++i)
        {
            if (Bag* bag = player->GetBagByPos(i))
            {
                for (uint32 j = 0; j < bag->GetBagSize(); ++j)
                {
                    if (Item* item = bag->GetItemByPos(j))
                    {
                        queueIfJunk(item);
                    }
                }
            }
        }
    }

    void ConvertPending(Player* player, std::vector<std::pair<ObjectGuid, uint32>> const& items)
    {
        for (auto const& [guid, count] : items)
        {
            Item* item = player->GetItemByGuid(guid);
            if (!item)
            {
                continue;
            }

            // Re-validate at convert time: the item may have been moved, used, equipped or
            // destroyed between the loot callback and this tick.
            ItemTemplate const* itemTemplate = item->GetTemplate();
            if (!itemTemplate || itemTemplate->Quality != ITEM_QUALITY_POOR)
            {
                continue;
            }

            if (IsQuestItem(itemTemplate))
            {
                continue;
            }

            if (ShouldKeepAsUpgrade(player, itemTemplate))
            {
                continue;
            }

            if (player->HasQuestForItem(itemTemplate->ItemId))
            {
                continue;
            }

            if (IsSaleChatEnabled())
            {
                SendTransactionInformation(player, item, count);
            }

            player->ModifyMoney(itemTemplate->SellPrice * count);
            player->DestroyItem(item->GetBagSlot(), item->GetSlot(), true);
        }
    }

    void SendTransactionInformation(Player* player, Item* item, uint32 count)
    {
        // Keep string templates centralized for easier localization migration.
        ItemTemplate const* itemTemplate = item->GetTemplate();
        uint8 linkLevel = player->GetLevel();
        std::string name;
        if (count > 1)
        {
            name = Acore::StringFormat(ITEM_LINK_MULTIPLE, itemTemplate->ItemId, linkLevel, itemTemplate->Name1, count);
        }
        else
        {
            name = Acore::StringFormat(ITEM_LINK_SINGLE, itemTemplate->ItemId, linkLevel, itemTemplate->Name1);
        }

        uint32 money = itemTemplate->SellPrice * count;
        uint32 gold = money / GOLD;
        uint32 silver = (money % GOLD) / SILVER;
        uint32 copper = (money % GOLD) % SILVER;

        std::string info;
        if (money < SILVER)
        {
            info = Acore::StringFormat(SOLD_FOR_COPPER, name, copper);
        }
        else if (money < GOLD)
        {
            if (copper > 0)
            {
                info = Acore::StringFormat(SOLD_FOR_SILVER_COPPER, name, silver, copper);
            }
            else
            {
                info = Acore::StringFormat(SOLD_FOR_SILVER, name, silver);
            }
        }
        else
        {
            if (copper > 0 && silver > 0)
            {
                info = Acore::StringFormat(SOLD_FOR_GOLD_SILVER_COPPER, name, gold, silver, copper);
            }
            else if (copper > 0)
            {
                info = Acore::StringFormat(SOLD_FOR_GOLD_COPPER, name, gold, copper);
            }
            else if (silver > 0)
            {
                info = Acore::StringFormat(SOLD_FOR_GOLD_SILVER, name, gold, silver);
            }
            else
            {
                info = Acore::StringFormat(SOLD_FOR_GOLD, name, gold);
            }
        }

        ChatHandler(player->GetSession()).SendSysMessage(info);
    }
};

void Addmod_junk_to_gold_plusScripts()
{
    new JunkToGoldPlus();
}
