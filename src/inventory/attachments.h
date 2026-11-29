#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

// Sticker and charm attachments on an econ item.
//
// CS2's own inventory screen remains responsible for applying them: this module
// only reads the attributes the game wrote, writes the same attributes back
// when an Armory item is recreated, and reports changes so the Bridge can
// persist them per Armory instance. It never applies an attachment on its own.
namespace Attachments
{
    // A gun model has up to six sticker positions ("sticker slot 0-5").
    inline constexpr int STICKER_SLOTS = 6;

    struct StickerSlot
    {
        bool  present = false;
        int   kit = 0;           // "sticker slot N id"; 0 = empty slot
        float wear = 0.0f;       // 0 = new, 1 = scraped off
        float scale = 1.0f;      // CS2 keeps this at 1.0
        float rotation = 0.0f;
        float offsetX = 0.0f;    // free placement, relative to `schema`
        float offsetY = 0.0f;
        bool  hasSchema = false; // an absent schema attribute is not 0
        int   schema = 0;        // the position the offsets are relative to
    };

    struct Charm
    {
        bool  present = false;
        int   kit = 0;           // "keychain slot 0 id"
        int   seed = 0;
        float x = 0.0f;
        float y = 0.0f;
        float z = 0.0f;
        bool  hasSticker = false;
        int   sticker = 0;       // a Sticker Slab's sealed sticker
        bool  hasHighlight = false;
        int   highlight = 0;     // a Major highlight clip
    };

    struct Set
    {
        std::array<StickerSlot, STICKER_SLOTS> stickers{};
        Charm charm{};

        bool Empty() const;
        bool operator==(const Set& other) const;
        bool operator!=(const Set& other) const { return !(*this == other); }
    };

    // Resolves the schema attribute definitions used for writes. Safe to call
    // repeatedly; reports what is missing once per failure.
    bool Initialize();
    bool Ready();
    const char* LastError();

    // Number of attributes `set` occupies on an item, including optional ones.
    std::size_t AttributeCount(const Set& set);

    // Reads the sticker / charm attributes of an econ item. False when the
    // attribute list could not be read at all; `out` is then fully cleared and
    // the caller must treat the read as inconclusive.
    bool Read(void* econItem, Set& out);
    bool ReadStickerSlotsViaItemView(std::uint64_t itemId, Set& out);

    // Appends `set`'s attributes into a freshly allocated attribute array.
    // Used when a weapon view's attribute list is built from scratch.
    std::size_t Append(void* attributeArray, std::size_t index, const Set& set);

    // Writes `set` onto an item through the schema's attribute setters, which
    // append or update by definition. `previous`, when given, is the state the
    // item held before: slots it used and `set` no longer does are cleared with
    // id 0 so the game drops them. `includeCharm` is false when the target list
    // is a second copy of the same item's attributes: CS2 creates one keychain
    // entity per list that carries the charm, and the id must live in one list.
    // `clearMissing` writes an empty (0) id into every slot the set does not
    // carry. The fake skin must not inherit the real item's stickers or charm,
    // so the apply path passes true once per view.
    bool Write(void* econItem, const Set& set, const Set* previous,
               bool includeCharm = true, bool clearMissing = false);
    // Writes to both embedded CAttributeLists of a live CEconItemView. Stickers
    // are mirrored into both; the charm is written once only.
    bool WriteItemView(std::uintptr_t itemView, const Set& set, const Set* previous,
                       bool clearMissing = false);
    // Updates sticker attributes only; charm and unrelated attributes are untouched.
    bool WriteStickerSlots(void* econItem, const Set& set, const Set* previous);

    // Updates the charm attributes only, on one attribute list. A charm with
    // `present == false` clears the keychain id (id 0) and nothing else.
    //
    // Do not use this on a live weapon view mid-match: every schema setter
    // faults on this client ("CallSetAttribute: threw"), and that fault storm
    // during a model build is what crashed the game at match start. Use
    // SetCharmIdInPlace for that.
    bool WriteCharm(void* econItem, const Charm& charm);

    // Rewrites "keychain slot 0 id" on the ordinary attribute list of a live
    // CEconItemView, straight into the vector entry that already carries it: no
    // schema setter, no allocation, no exception. Returns how many entries were
    // changed (0 when the view carries no charm attribute). This is the one-charm
    // pass's mechanism - the world model build sees id 0, the first-person build
    // sees the real kit. Pass the CEconItemView, not its CAttributeList.
    int SetCharmIdInPlace(void* itemView, int kit);

    // Zeros "keychain slot 0 id" on both attribute lists of a live
    // CEconItemView, in place: no schema setter (every one of them faults on a
    // live view on this client), no allocation. This is how a charm is removed:
    // the attribute is what CS2 rebuilds the charm from, so a removal that only
    // took the entities off came back on the next model build. Returns how many
    // entries were changed.
    int ClearCharmInPlace(void* itemView);

    // Drops the real item's paint, charm and StatTrak entries from the networked
    // attribute list of a live CEconItemView, in place: no setter, no
    // allocation. Every other entry in that list is kept, because the stickers
    // CS2 reads for the fake skin live there too.
    //
    // The list is rebuilt from the equipped item (the view restores its custom
    // attributes), so a one-time clear is not enough: the real charm came back
    // beside the Armory one, the real "kill eater" came back as a second StatTrak
    // badge, and a real paint left in this list wins over the ordinary one when
    // CS2 builds the material - the weapon then shows the real skin with the
    // Armory's stickers on it. Call this every apply pass; it does nothing when
    // the list carries none of them. `removedPaint` reports whether the paint
    // entries were among them, so the caller can rebuild the material.
    int StripNetworkedCharmAndStatTrak(void* itemView, bool* removedPaint = nullptr);

    // One-line description for diagnostics.
    void Describe(const Set& set, char* out, std::size_t size);

    // Reads every managed Armory item, and when a sticker or charm the player
    // changed in game has settled, queues it for the Bridge to persist. Called
    // on the game thread while the inventory is open; Armory mode only.
    void ObserveAndPersist();

    /**
     * A case opened in CS2, as the Bridge has to hear it: the case and its key
     * are spent, and the drop becomes an Armory instance under the same id the
     * runtime gave the item in the game.
     */
    struct ContainerOpen
    {
        std::string caseInstanceId;
        std::string keyInstanceId;
        std::string dropInstanceId;
        std::string createdAt;        // ISO
        std::string tradableAfter;    // ISO
        int   definition = 0;
        int   paintKit = 0;
        int   rarity = 1;
        int   quality = 4;
        int   seed = 0;
        float wear = 0.0f;
        bool  statTrak = false;
        bool  souvenir = false;
    };

    // Reports one container opening to the Bridge (the detection file it polls).
    void RecordContainerOpen(const ContainerOpen& open);

    // A tool the runtime spent in the player's place - the Charm Detachment
    // Pack. The Armory profile owns the count, so the Bridge has to be told or
    // its next Apply puts the pack straight back and CS2's popup never sees it
    // leave (it keeps spinning). `instanceId` is the Armory instance the
    // projection came from.
    void RecordToolConsumed(const std::string& instanceId);

    // Immediately persist an attachment applied through CS2's UseTool flow.
    // This avoids relying on the observer having captured a pre-apply baseline.
    void RecordApplied(
        std::uint64_t itemId,
        const Set& applied,
        const char* sourceToolInstanceId,
        bool charm,
        int stickerSlot,
        bool sourceToolConsumed,
        // A patch tool on an agent: same slot, but the Bridge consumes a
        // "patch" instance rather than a "sticker" one.
        bool patch = false);
}
