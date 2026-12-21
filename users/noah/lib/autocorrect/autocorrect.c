// ────────────────────────────────────────────────────────────────────────────
// Autocorrect
// ────────────────────────────────────────────────────────────────────────────

#include QMK_KEYBOARD_H // IWYU pragma: keep

#include "autocorrect.h"
#include "autocorrect_switch.h"

#include <string.h>

#include "../compat/qmk_autocorrect_setting.h"
#include "../macro/host_layout.h"
#include "../macro/macro_payload.h"
#include "../macro/macro_slot_provider.h"
#include "../macro/profile_macro_provider.h"
#include "../macro/typing_stage.h"
#include "autocorrect_feedback.h"
#include "../profile/runtime/active_profile_autocorrect_runtime.h"
#include "../profile/runtime/active_profile_settings_runtime.h"

// How long the leader waits after its last key until settings are live, and
// the compiled default (D-F71).
#ifdef NOAH_LEADER_TIMEOUT_MS
#    define AUTOCORRECT_LEADER_TIMEOUT_MS NOAH_LEADER_TIMEOUT_MS
#else
#    define AUTOCORRECT_LEADER_TIMEOUT_MS 2000
#endif

// What the stage is waiting for. Anything but idle holds every later key back.
typedef enum {
    AUTOCORRECT_IDLE = 0,
    AUTOCORRECT_LOOKUP,              // The key at the head of the queue ended a word.
    AUTOCORRECT_UNDO_START,          // The Backspace at the head may undo a correction.
    AUTOCORRECT_MACRO_START,         // A macro key's turn has come.
    AUTOCORRECT_CORRECTING,          // A text correction is being typed.
    AUTOCORRECT_UNDOING,             // A correction's undo is being typed.
    AUTOCORRECT_ERASING,             // A typo is being erased for its macro.
    AUTOCORRECT_REPLACEMENT_START,   // The typo is erased; its macro comes next.
    AUTOCORRECT_REPLACEMENT_PLAYING, // That macro is playing.
    AUTOCORRECT_MACRO_PLAYING,       // The macro whose turn came is playing.
    AUTOCORRECT_LEADER_MATCH,        // A character joined what the leader holds.
    AUTOCORRECT_LEADER_ENTER,        // Enter asks the leader to send what it holds.
    AUTOCORRECT_LEADER_SENDING       // What the leader matched is being typed.
} autocorrect_state_t;

// What the keyboard knows of the word on screen. A correction can be undone
// only while its word goes from corrected to undoable, so forgetting the
// word, whenever that happens, ends the undo with it.
typedef enum {
    AUTOCORRECT_WORD_FOLLOWED = 0, // `length` characters of it have been read.
    AUTOCORRECT_WORD_SUSPENDED,    // Nothing is corrected until the next word end.
    AUTOCORRECT_WORD_LEFT_ALONE,   // An undo put it back as typed; it is not corrected again.
    AUTOCORRECT_WORD_CORRECTING,   // Its correction is being typed.
    AUTOCORRECT_WORD_CORRECTED,    // Its correction is typed; the key that ended it comes next.
    AUTOCORRECT_WORD_UNDOABLE,     // That key is out: Backspace next undoes the correction.
    AUTOCORRECT_WORD_RESTORING,    // The undo is being typed.
} autocorrect_word_t;

// A usage going down keeps the matrix key it came from: its kind is
// AUTOCORRECT_EDGE_DOWN plus that key, a key being one more than its matrix
// index and zero for no key the stage knows of.
typedef enum {
    AUTOCORRECT_EDGE_UP = 0,
    AUTOCORRECT_EDGE_MODS,
    AUTOCORRECT_EDGE_MACRO,
    AUTOCORRECT_EDGE_LEADER,
    AUTOCORRECT_EDGE_CLICK,
    AUTOCORRECT_EDGE_DOWN,
} autocorrect_edge_kind_t;

enum { AUTOCORRECT_NO_KEY = 0u };
_Static_assert(AUTOCORRECT_EDGE_DOWN + MATRIX_ROWS * MATRIX_COLS <= UINT8_MAX, "a usage going down and its key fit a change's kind");

// One change the host has yet to see: a usage up or down, the modifiers, or a
// macro slot to start.
typedef struct {
    uint8_t kind;
    uint8_t value;
} autocorrect_edge_t;

typedef enum {
    AUTOCORRECT_KEY_NOTHING = 0, // A lock key, or a dead key waiting for its second stroke.
    AUTOCORRECT_KEY_CHARACTER,
    AUTOCORRECT_KEY_BACKSPACE,
    AUTOCORRECT_KEY_ENTER, // Enter or Tab: a word end that prints nothing to take back.
    AUTOCORRECT_KEY_FRESH_START,
    AUTOCORRECT_KEY_SUSPEND,
} autocorrect_key_t;

typedef enum {
    AUTOCORRECT_FORM_AS_WRITTEN = 0,
    AUTOCORRECT_FORM_FIRST_CAPITAL,
    AUTOCORRECT_FORM_CAPITALS,
} autocorrect_form_t;

// The typo found in the word and what replaces it: the matched part of the
// word in characters, and the correction's row.
typedef struct {
    uint16_t correction;
    uint8_t  start;
    uint8_t  length;
    uint8_t  macro;     // The slot a macro correction plays.
    bool     found;
    bool     plays;     // The correction is a macro, not text.
    bool     unchanged; // The word already reads as the correction would leave it.
} autocorrect_choice_t;

enum { AUTOCORRECT_TEXT_MAX = NOAH_AUTOCORRECT_WORD_MAX + NOAH_PROFILE_AUTOCORRECT_V1_CORRECTION_MAX };

typedef struct {
    // Usages and modifiers as live ownership last had them, and as the host
    // has been shown them. They differ by the queue and by keys that were
    // down when a correction began, which stay out until released.
    uint8_t            live[32], shown[32];
    uint8_t            live_mods, shown_mods;
    autocorrect_edge_t queue[NOAH_AUTOCORRECT_QUEUE_SIZE];
    uint8_t            head, count;
    // The word being typed, as the host shows it. After a correction it still
    // holds the word as typed, for the undo.
    uint16_t word[NOAH_AUTOCORRECT_WORD_MAX];
    uint8_t  length;
    uint8_t  known; // autocorrect_word_t
    uint8_t  state;
    uint16_t dead;            // A dead key's stroke, waiting for its second.
    uint16_t lookup_position; // Part-of-word typos compared so far.
    uint32_t lookup_list;     // The list's publication they were compared in.
    autocorrect_choice_t choice;
    uint8_t  kept, typed;     // Of the corrected word: characters unchanged, characters typed.
    uint8_t  watched;         // The usage whose hold is timed, zero for none.
    uint8_t  leaders;         // Leader presses queued and not yet read.
    uint32_t watched_at;
    uint32_t leader_at;       // The leader's last key: its timeout counts from here.
    uint32_t caps_shown_at;   // When the host was last shown Caps Lock going down.
    bool     synced : 1;      // live and shown describe the reports since the stage last ran.
    bool     resumed : 1;     // The stage has just started reading reports again.
    bool     on : 1;
    bool     allowed : 1;     // The override, as the stage last read it.
    bool     lagging : 1;     // A change did not fit the queue and waits in the report.
    bool     head_decided : 1;   // The ending key at the head has had its lookup.
    bool     watch_started : 1;
    bool     watched_end : 1;    // The watched key ended a word.
    bool     ending_enter : 1;   // The key that ended the word prints nothing.
    // Leading (D-F71): what is typed is held in `word`, never shown, until
    // it is a typed form that fires after the leader or is dropped. There is no word
    // meanwhile.
    bool     leading : 1;
} autocorrect_t;

static autocorrect_t autocorrect;

keypos_t noah_typing_stage_noted_key;

// No key the stage knows of: a position outside the matrix.
static const keypos_t autocorrect_no_key = {.row = MATRIX_ROWS, .col = MATRIX_COLS};

// The scan's workspace for one correction: its bytes, its characters, and the
// word as it leaves it. Static, so the longest correction costs the scan's
// stack nothing; only the scan's lookup and start use it, one after another.
static struct {
    uint8_t  bytes[NOAH_PROFILE_AUTOCORRECT_V1_CORRECTION_MAX];
    uint16_t correction[NOAH_PROFILE_AUTOCORRECT_V1_CORRECTION_MAX];
    uint16_t text[AUTOCORRECT_TEXT_MAX];
} autocorrect_work;

#if UINTPTR_MAX == UINT32_MAX
_Static_assert(sizeof(autocorrect_t) <= NOAH_AUTOCORRECT_EMBEDDED_STATE_BUDGET, "autocorrect state exceeded its firmware regression policy");
_Static_assert(sizeof(autocorrect_work) <= NOAH_AUTOCORRECT_EMBEDDED_WORK_BUDGET, "autocorrect's correction workspace exceeded its firmware regression policy");
#endif
_Static_assert(NOAH_AUTOCORRECT_QUEUE_SIZE <= UINT8_MAX && NOAH_AUTOCORRECT_QUEUE_START_MAX < NOAH_AUTOCORRECT_QUEUE_STOP_AT && NOAH_AUTOCORRECT_QUEUE_STOP_AT < NOAH_AUTOCORRECT_QUEUE_SIZE, "the queue is indexed in a byte");
_Static_assert(NOAH_AUTOCORRECT_STROKES_MAX >= NOAH_AUTOCORRECT_WORD_MAX + 2u * NOAH_PROFILE_AUTOCORRECT_V1_CORRECTION_MAX, "the longest correction, every character two strokes, is typed");
_Static_assert(NOAH_PROFILE_AUTOCORRECT_V1_MACRO_SLOTS <= UINT8_MAX + 1u, "a macro correction's slot is kept in a byte");
_Static_assert(AUTOCORRECT_TEXT_MAX + 1u <= UINT8_MAX, "a corrected word and its ending are counted in a byte");

// ── Characters ──────────────────────────────────────────────────────────────

static bool autocorrect_is_capital(uint16_t character) {
    uint32_t folded;
    return noah_profile_autocorrect_v1_fold(character, &folded) && folded != character;
}

static uint16_t autocorrect_folded(uint16_t character) {
    uint32_t folded;
    return noah_profile_autocorrect_v1_fold(character, &folded) ? (uint16_t)folded : character;
}

static bool autocorrect_capital(uint16_t character, uint16_t *capital) {
    uint32_t found;
    if (!noah_profile_autocorrect_v1_capital(character, &found)) return false;
    *capital = (uint16_t)found;
    return true;
}

static bool autocorrect_is_word_character(uint16_t character) {
    return character == NOAH_PROFILE_AUTOCORRECT_V1_APOSTROPHE || noah_profile_autocorrect_v1_fold(character, NULL);
}

// Caps Lock changes letters only. macOS shows a capital whatever Shift does;
// every other host exchanges the two cases.
static uint16_t autocorrect_under_caps_lock(uint16_t character, bool macos) {
    uint16_t capital;
    if (autocorrect_capital(character, &capital)) return capital;
    return macos ? character : autocorrect_folded(character);
}

// The character whose strokes show `character` on this host now, and how
// many strokes that is; zero when nothing the layout types shows it.
static uint8_t autocorrect_strokes_for(const macro_payload_typing_host_t *host, bool caps_lock, uint16_t character, uint16_t *typed) {
    uint16_t strokes[2];
    uint16_t capital;

    *typed = character;
    if (caps_lock) {
        if (autocorrect_capital(character, &capital)) {
            // A small letter: the other case's strokes, which macOS cannot give.
            if (host->macos) return 0u;
            *typed = capital;
        } else if (autocorrect_is_capital(character) && !host->macos) {
            *typed = autocorrect_folded(character);
        }
    }
    if (!host_layout_lookup((const host_layout_t *)host->layout, *typed, strokes)) return 0u;
    return strokes[1] ? 2u : 1u;
}

// ── The word ────────────────────────────────────────────────────────────────

static void autocorrect_forget(bool suspend) {
    // While leading there is no word: what is held is the leader's.
    if (autocorrect.leading) return;
    autocorrect.length = 0u;
    autocorrect.dead   = 0u;
    autocorrect.known  = suspend ? AUTOCORRECT_WORD_SUSPENDED : AUTOCORRECT_WORD_FOLLOWED;
}

// The word without the apostrophes before and after it: what a typo matches.
static uint8_t autocorrect_core(uint8_t *start) {
    uint8_t first = 0u, end = autocorrect.length;
    while (first < end && autocorrect.word[first] == NOAH_PROFILE_AUTOCORRECT_V1_APOSTROPHE)
        first++;
    while (end > first && autocorrect.word[end - 1u] == NOAH_PROFILE_AUTOCORRECT_V1_APOSTROPHE)
        end--;
    *start = first;
    return (uint8_t)(end - first);
}

// Whether the list has a correction that fires as a word ends, read once a
// publication (D-F71): a list of replacements that fire only after the leader
// leaves typing alone until Leader. Finding out may read every row from
// storage, so only the scan reads it; the report path, which asks on every
// report, reads only the answer.
static struct {
    uint32_t publication;
    bool     read, fires;
} autocorrect_words;

static __attribute__((noinline)) void autocorrect_read_list(void) {
    uint32_t publication = noah_active_profile_autocorrect_publication();
    if (autocorrect_words.read && autocorrect_words.publication == publication) return;
    autocorrect_words.fires       = noah_profile_autocorrect_v1_fires_as_typed(noah_active_profile_autocorrect_list());
    autocorrect_words.publication = publication;
    autocorrect_words.read        = true;
}

// From a publication to the scan that reads it, the answer is the one for the
// list before. Either answer keeps every report whole: the stage leaves the
// path only once nothing is held back, and joining it shows the keys as they
// are. Keeping the old one only spares the word being typed, which a report
// passing unread would suspend.
static bool autocorrect_has_list(void) {
    return autocorrect_words.fires;
}

static bool autocorrect_has_leader(void) {
    return noah_active_profile_autocorrect_list()->leader_typos != 0u;
}

// Characters as the list's folded UTF-8: their length in bytes, or zero when
// they are more than a typed form can be.
static uint8_t autocorrect_folded_bytes(const uint16_t *characters, uint8_t count, uint8_t bytes[NOAH_PROFILE_AUTOCORRECT_V1_TEXT_MAX]) {
    uint8_t size = 0u;

    for (uint8_t index = 0u; index < count; index++) {
        uint16_t character = autocorrect_folded(characters[index]);
        uint8_t  width     = character < 0x80u ? 1u : character < 0x800u ? 2u : 3u;
        if (size + width > NOAH_PROFILE_AUTOCORRECT_V1_TEXT_MAX) return 0u;
        if (width == 1u) {
            bytes[size++] = (uint8_t)character;
        } else if (width == 2u) {
            bytes[size++] = (uint8_t)(0xC0u | (character >> 6u));
            bytes[size++] = (uint8_t)(0x80u | (character & 0x3Fu));
        } else {
            bytes[size++] = (uint8_t)(0xE0u | (character >> 12u));
            bytes[size++] = (uint8_t)(0x80u | ((character >> 6u) & 0x3Fu));
            bytes[size++] = (uint8_t)(0x80u | (character & 0x3Fu));
        }
    }
    return size;
}

// ── Reading keys ────────────────────────────────────────────────────────────

static bool autocorrect_bit(const uint8_t keys[32], uint8_t usage) {
    return (keys[usage / 8u] & (1u << (usage % 8u))) != 0u;
}

static void autocorrect_set_bit(uint8_t keys[32], uint8_t usage, bool on) {
    if (on) keys[usage / 8u] |= (uint8_t)(1u << (usage % 8u));
    else keys[usage / 8u] &= (uint8_t)~(1u << (usage % 8u));
}

// What a key going down types, from the host layout and the modifiers the
// host sees with it.
static autocorrect_key_t autocorrect_read_key(uint8_t usage, uint8_t mods, uint16_t *character) {
    const macro_payload_typing_host_t host   = macro_payload_typing_host();
    const host_layout_t              *layout = (const host_layout_t *)host.layout;
    // Option types characters on macOS from either side; elsewhere only Right
    // Alt is AltGr, and Left Alt makes a shortcut as Ctrl and GUI do.
    uint8_t  altgr    = host.macos ? MOD_BIT(KC_LEFT_ALT) | MOD_BIT(KC_RIGHT_ALT) : MOD_BIT(KC_RIGHT_ALT);
    bool     shortcut = (mods & (uint8_t)~(MOD_BIT(KC_LEFT_SHIFT) | MOD_BIT(KC_RIGHT_SHIFT) | altgr)) != 0u;
    uint16_t dead     = autocorrect.dead;
    uint16_t stroke;
    uint8_t  key = usage;

    if (usage == KC_CAPS_LOCK || usage == KC_NUM_LOCK || usage == KC_SCROLL_LOCK) return AUTOCORRECT_KEY_NOTHING;
    autocorrect.dead = 0u;
    if (shortcut) return AUTOCORRECT_KEY_FRESH_START;
    if (usage == KC_BACKSPACE) {
        if (dead) return AUTOCORRECT_KEY_SUSPEND;
        // With Option or AltGr it deletes more than a character.
        return (mods & altgr) ? AUTOCORRECT_KEY_FRESH_START : AUTOCORRECT_KEY_BACKSPACE;
    }
    if (usage == KC_ENTER || usage == KC_KP_ENTER || usage == KC_TAB) return dead ? AUTOCORRECT_KEY_SUSPEND : AUTOCORRECT_KEY_ENTER;

    if (host.iso && key == KC_GRAVE) key = KC_NONUS_BACKSLASH;
    else if (host.iso && key == KC_NONUS_BACKSLASH) key = KC_GRAVE;
    stroke = (uint16_t)(key | ((mods & (MOD_BIT(KC_LEFT_SHIFT) | MOD_BIT(KC_RIGHT_SHIFT))) ? HOST_LAYOUT_STROKE_SHIFT : 0u) | ((mods & altgr) ? HOST_LAYOUT_STROKE_ALTGR : 0u));
    if (dead) {
        // A dead key the layout does not resolve leaves the word unknown.
        if (!host_layout_compose(layout, dead, stroke, character)) return AUTOCORRECT_KEY_SUSPEND;
    } else {
        switch (host_layout_stroke_types(layout, stroke, character)) {
            case HOST_LAYOUT_TYPES_CHARACTER:
                break;
            case HOST_LAYOUT_TYPES_DEAD_KEY:
                autocorrect.dead = stroke;
                return AUTOCORRECT_KEY_NOTHING;
            default:
                // The keypad types characters the layouts do not record; any
                // other key moves the cursor, deletes or types nothing.
                return (usage >= KC_KP_SLASH && usage <= KC_KP_DOT) || usage == KC_KP_EQUAL || usage == KC_KP_COMMA ? AUTOCORRECT_KEY_SUSPEND : AUTOCORRECT_KEY_FRESH_START;
        }
    }
    if (macro_payload_unicode_caps_lock()) *character = autocorrect_under_caps_lock(*character, host.macos);
    return AUTOCORRECT_KEY_CHARACTER;
}

static void autocorrect_watch(uint8_t usage, bool ends_word) {
    autocorrect.watched       = usage;
    autocorrect.watch_started = false;
    autocorrect.watched_end   = ends_word;
}

// The chance to undo is over and the next word starts fresh. Unlike
// forgetting, this keeps a dead key that has just been read.
static void autocorrect_end_undo(void) {
    if (autocorrect.known != AUTOCORRECT_WORD_UNDOABLE) return;
    autocorrect.known  = AUTOCORRECT_WORD_FOLLOWED;
    autocorrect.length = 0u;
}

// A word end with nothing left to decide: after a correction that a printing
// key ended, the next key may undo it; otherwise the next word starts fresh.
static void autocorrect_end_word(uint8_t usage) {
    if (autocorrect.known == AUTOCORRECT_WORD_CORRECTED && !autocorrect.ending_enter) autocorrect.known = AUTOCORRECT_WORD_UNDOABLE;
    else autocorrect_forget(false);
    autocorrect_watch(usage, true);
}

// A key going down as the host is about to see it. False when it has to wait
// at the head of the queue: it ended a word that may be a typo, or it may undo
// a correction. It is read once: the key that waited is not read again when
// its turn comes (autocorrect_pump).
static bool autocorrect_key_down(uint8_t usage) {
    uint16_t          character = 0u;
    autocorrect_key_t key;
    uint8_t           start;
    bool              composed;

    if (!autocorrect.on) return true;
    composed = autocorrect.dead != 0u;
    key      = autocorrect_read_key(usage, autocorrect.shown_mods, &character);
    if (autocorrect.known == AUTOCORRECT_WORD_UNDOABLE) {
        if (key == AUTOCORRECT_KEY_BACKSPACE) {
            autocorrect.state = AUTOCORRECT_UNDO_START;
            return false;
        }
        autocorrect_end_undo();
    }
    switch (key) {
        case AUTOCORRECT_KEY_NOTHING:
            return true;
        case AUTOCORRECT_KEY_FRESH_START:
            autocorrect_forget(false);
            return true;
        case AUTOCORRECT_KEY_SUSPEND:
            autocorrect_forget(true);
            return true;
        case AUTOCORRECT_KEY_BACKSPACE:
            // With no character of the word left, it deletes into text the
            // keyboard no longer knows.
            if (autocorrect.known != AUTOCORRECT_WORD_SUSPENDED) {
                if (autocorrect.length) autocorrect.length--;
                else autocorrect_forget(true);
            }
            autocorrect_watch(usage, false);
            return true;
        case AUTOCORRECT_KEY_CHARACTER:
            if (autocorrect_is_word_character(character)) {
                if (autocorrect.known != AUTOCORRECT_WORD_SUSPENDED) {
                    if (autocorrect.length == NOAH_AUTOCORRECT_WORD_MAX) autocorrect_forget(true);
                    else autocorrect.word[autocorrect.length++] = character;
                }
                autocorrect_watch(usage, false);
                return true;
            }
            break;
        case AUTOCORRECT_KEY_ENTER:
        default:
            break;
    }
    // The word ended. Ended by a character a dead key composed, it is passed
    // over: that dead key is already with the host, which is in the middle of
    // composing and cannot have text erased behind it.
    if (autocorrect.allowed && autocorrect.known == AUTOCORRECT_WORD_FOLLOWED && !composed && autocorrect_core(&start) != 0u) {
        autocorrect.ending_enter    = key == AUTOCORRECT_KEY_ENTER;
        autocorrect.lookup_position = 0u;
        autocorrect.choice.found    = false;
        autocorrect.state           = AUTOCORRECT_LOOKUP;
        return false;
    }
    autocorrect_end_word(usage);
    return true;
}

// ── The leader ──────────────────────────────────────────────────────────────

// A queued key as a matrix position, or no key the stage knows of.
static keypos_t autocorrect_key_at(uint8_t key) {
    return key != AUTOCORRECT_NO_KEY ? (keypos_t){.row = (uint8_t)((key - 1u) / MATRIX_COLS), .col = (uint8_t)((key - 1u) % MATRIX_COLS)} : autocorrect_no_key;
}

// Leading ends: what was held goes, leading's colour with it, and the next
// word starts fresh.
static void autocorrect_lead_end(void) {
    autocorrect.leading = false;
    noah_autocorrect_feedback_lead_end();
    autocorrect_forget(false);
}

// The Leader key's turn (D-F71): what is typed from now is held. Leader again
// starts over. A list with nothing that fires after the leader has nothing to wait
// for, so then it does nothing. Leading shows on the Leader key, `key`
// (D-F72).
static void autocorrect_lead_begin(uint8_t key) {
    if (!autocorrect_has_leader()) return;
    autocorrect_lead_end();
    autocorrect.leading   = true;
    autocorrect.watched   = 0u;
    autocorrect.leader_at = timer_read32();
    noah_autocorrect_feedback_lead_begin(autocorrect_key_at(key));
}

// A key the leader acts on: lighting is given it, since what is held may be
// sent on it (D-F70), and the timeout counts from it.
static void autocorrect_lead_note(uint8_t key) {
    noah_autocorrect_feedback_key(autocorrect_key_at(key));
    autocorrect.leader_at = timer_read32();
}

// A key going down while leading, as the host is about to see it. False keeps
// it from the host: a character joins what is held, and Enter, Escape and
// Backspace act on what is held. True lets a key that types no character end
// leading, with nothing sent, and act as itself.
static bool autocorrect_lead_key(uint8_t usage, uint8_t key) {
    uint16_t          character = 0u, dead = autocorrect.dead;
    autocorrect_key_t kind;

    // A lock key is itself and leaves a dead key waiting. Escape ends leading;
    // Tab ends it and is itself.
    if (usage == KC_CAPS_LOCK || usage == KC_NUM_LOCK || usage == KC_SCROLL_LOCK) return true;
    if (usage == KC_ESCAPE || usage == KC_TAB) {
        autocorrect_lead_end();
        return usage == KC_TAB;
    }
    kind = autocorrect_read_key(usage, autocorrect.shown_mods, &character);
    if (dead && kind == AUTOCORRECT_KEY_SUSPEND) {
        // After a dead key still waiting: Backspace takes the dead key back
        // and Enter is Enter. Any other key is read again on its own: one
        // that types no character acts as itself, and a character the layout
        // composes nothing with was meant for what is held, and drops it.
        if (usage == KC_BACKSPACE) {
            autocorrect.leader_at = timer_read32();
            return false;
        }
        if (usage == KC_ENTER || usage == KC_KP_ENTER) {
            kind = AUTOCORRECT_KEY_ENTER;
        } else {
            kind = autocorrect_read_key(usage, autocorrect.shown_mods, &character);
            if (kind == AUTOCORRECT_KEY_CHARACTER || kind == AUTOCORRECT_KEY_NOTHING) {
                autocorrect_lead_end();
                return false;
            }
        }
    }
    switch (kind) {
        case AUTOCORRECT_KEY_CHARACTER:
            // No typed form is longer than the word the keyboard follows.
            if (autocorrect.length == NOAH_AUTOCORRECT_WORD_MAX) {
                autocorrect_lead_end();
                return false;
            }
            autocorrect.word[autocorrect.length++] = character;
            autocorrect_lead_note(key);
            autocorrect.state = AUTOCORRECT_LEADER_MATCH;
            return false;
        case AUTOCORRECT_KEY_BACKSPACE:
            if (!autocorrect.length) {
                autocorrect_lead_end();
                return false;
            }
            autocorrect.length--;
            autocorrect.leader_at = timer_read32();
            return false;
        case AUTOCORRECT_KEY_ENTER:
            autocorrect_lead_note(key);
            autocorrect.state = AUTOCORRECT_LEADER_ENTER;
            return false;
        case AUTOCORRECT_KEY_NOTHING:
            // A dead key waits for its second stroke, held as what it will
            // compose is.
            autocorrect.leader_at = timer_read32();
            return false;
        case AUTOCORRECT_KEY_SUSPEND:
            // A keypad character: the keyboard does not follow what it types.
            autocorrect_lead_end();
            autocorrect_forget(true);
            return true;
        default:
            // A shortcut, or a key that moves the cursor or deletes.
            autocorrect_lead_end();
            return true;
    }
}

// ── The queue ───────────────────────────────────────────────────────────────

static bool autocorrect_push(uint8_t kind, uint8_t value) {
    keypos_t noted = noah_typing_stage_noted_key;

    if (autocorrect.count == NOAH_AUTOCORRECT_QUEUE_SIZE) return false;
    if (kind == AUTOCORRECT_EDGE_DOWN && noted.row < MATRIX_ROWS && noted.col < MATRIX_COLS) kind = (uint8_t)(kind + noted.row * MATRIX_COLS + noted.col + 1u);
    autocorrect.queue[((uint16_t)autocorrect.head + autocorrect.count) % NOAH_AUTOCORRECT_QUEUE_SIZE] = (autocorrect_edge_t){.kind = kind, .value = value};
    autocorrect.count++;
    return true;
}

static void autocorrect_pop(void) {
    autocorrect.head = (uint8_t)(((uint16_t)autocorrect.head + 1u) % NOAH_AUTOCORRECT_QUEUE_SIZE);
    autocorrect.count--;
}

// Shows the host the next change at the head of the queue, unless it has to
// wait: one key change a scan, with the modifier change before it, so a
// press and its release never share a report, and neither do two modifier
// changes (a modifier tapped between scans). Caps Lock's release also waits
// until the host has seen it held TAP_HOLD_CAPS_DELAY, as a tap holds it:
// both edges of a tap can reach the queue before a scan, and macOS ignores a
// shorter press. True when what the host is shown changed.
static __attribute__((noinline)) bool autocorrect_pump(void) {
    bool changed = false, mods_shown = false;

    while (autocorrect.count && autocorrect.state == AUTOCORRECT_IDLE) {
        autocorrect_edge_t edge = autocorrect.queue[autocorrect.head];

        switch (edge.kind < AUTOCORRECT_EDGE_DOWN ? edge.kind : AUTOCORRECT_EDGE_DOWN) {
            case AUTOCORRECT_EDGE_MODS:
                if (mods_shown) return changed;
                mods_shown             = true;
                autocorrect.shown_mods = edge.value;
                break;
            case AUTOCORRECT_EDGE_UP:
                if (edge.value == KC_CAPS_LOCK && timer_elapsed32(autocorrect.caps_shown_at) < TAP_HOLD_CAPS_DELAY) return changed;
                autocorrect_set_bit(autocorrect.shown, edge.value, false);
                break;
            case AUTOCORRECT_EDGE_LEADER:
                autocorrect.leaders--;
                autocorrect_lead_begin(edge.value);
                break;
            case AUTOCORRECT_EDGE_CLICK:
                autocorrect_lead_end();
                break;
            case AUTOCORRECT_EDGE_DOWN:
                if (autocorrect.leading) {
                    // Held, never shown, unless it ends leading and acts as
                    // itself.
                    if (autocorrect_lead_key(edge.value, (uint8_t)(edge.kind - AUTOCORRECT_EDGE_DOWN))) autocorrect_set_bit(autocorrect.shown, edge.value, true);
                    break;
                }
                if (autocorrect.head_decided) {
                    // The key that ended a word, read when it reached the
                    // head: the word has had its lookup, and the key is not
                    // read a second time.
                    autocorrect.head_decided = false;
                    if (autocorrect.on) autocorrect_end_word(edge.value);
                } else if (!autocorrect_key_down(edge.value)) {
                    // It ended a word that may be replaced, or may undo one:
                    // lighting is given its key now, and told if either begins.
                    noah_autocorrect_feedback_key(autocorrect_key_at((uint8_t)(edge.kind - AUTOCORRECT_EDGE_DOWN)));
                    return changed;
                }
                autocorrect_set_bit(autocorrect.shown, edge.value, true);
                break;
            default:
                // A macro key ends leading with nothing sent, and plays.
                if (autocorrect.leading) autocorrect_lead_end();
                autocorrect.state = AUTOCORRECT_MACRO_START;
                return changed;
        }
        autocorrect_pop();
        changed = true;
        if (edge.kind >= AUTOCORRECT_EDGE_DOWN && edge.value == KC_CAPS_LOCK) autocorrect.caps_shown_at = timer_read32();
        if (edge.kind != AUTOCORRECT_EDGE_MODS) break;
    }
    return changed;
}

// A change that finds the queue full stays in the report and is read again
// at the next scan. The scan keeps that from happening: it stops a correction
// once the queue is nearly full (autocorrect_stop_before_full).
static bool autocorrect_queue_change(uint8_t kind, uint8_t value) {
    bool queued = autocorrect_push(kind, value);

    if (!queued) autocorrect.lagging = true;
    return queued;
}

// ── The typing stage ────────────────────────────────────────────────────────

// The stage follows words whenever the profile has autocorrect on and a list,
// whatever the override says, so switching back on by key finds it knowing
// where the next word starts.
static bool autocorrect_wanted(void) {
    return noah_qmk_autocorrect_stored() && autocorrect_has_list();
}

// The stage is in the report path while it follows words, and from a Leader
// press, whatever the switches say: the leader ignores them (D-F71). Leading
// and what waits behind it keep it there until they are done.
static bool autocorrect_in_path(void) {
    return autocorrect_wanted() || autocorrect.leaders != 0u;
}

static bool autocorrect_holding(void) {
    return autocorrect.state != AUTOCORRECT_IDLE || autocorrect.count != 0u || autocorrect.leading;
}

static bool autocorrect_settled(void) {
    return !autocorrect_holding() && !autocorrect.lagging && autocorrect.live_mods == autocorrect.shown_mods && memcmp(autocorrect.live, autocorrect.shown, sizeof(autocorrect.live)) == 0;
}

// The reports since the stage last ran have all been read, and still are.
static bool autocorrect_reading(void) {
    return autocorrect.synced && (autocorrect_in_path() || !autocorrect_settled());
}

bool noah_typing_stage_active(void) {
    if (autocorrect_in_path() || (autocorrect.synced && !autocorrect_settled())) return true;
    // This is asked for every report: one is passing unread, so what the
    // stage holds no longer describes what the host sees.
    autocorrect.synced = false;
    autocorrect.on     = false;
    return false;
}

// The report hook only records: it reads what changed since the report
// before, queues it and answers with what the host has been shown so far.
// The scan reads the queue as typing and shows it, a change at a time. This
// runs deep inside key processing, on the reviewed stack paths, so it calls
// nothing that looks anything up.
void noah_typing_stage_keys(uint8_t keys[32], const uint8_t macro_keys[32], uint8_t macro_mods) {
    uint8_t mods   = (uint8_t)(get_mods() | get_weak_mods() | get_oneshot_mods());
    bool    typing = false;

    // A change the report before could not queue is read again here, with
    // whatever this report adds: no noted key is theirs for certain.
    if (autocorrect.lagging) noah_typing_stage_noted_key = autocorrect_no_key;

    if (!autocorrect.synced) {
        // Reports went out unread: the keyboard does not know where the word
        // on screen began, so the scan suspends it. The host may already
        // have any key of this report down, so all of them stay shown as
        // they are, and none is released and pressed again. Each is still
        // read as going down, which misses no key that ends a word: the one
        // this report is for may be such a key.
        memset(autocorrect.live, 0, sizeof(autocorrect.live));
        for (uint8_t index = 0u; index < 32u; index++)
            autocorrect.shown[index] = (uint8_t)(keys[index] & ~macro_keys[index]);
        autocorrect.live_mods = autocorrect.shown_mods = (uint8_t)(mods & ~macro_mods);
        autocorrect.synced                             = true;
        autocorrect.resumed                            = true;
    }
    // The person's own keys: what a macro holds is not theirs, and while it
    // holds a usage or modifier theirs stays as it last was.
    mods = (uint8_t)((mods & ~macro_mods) | (autocorrect.live_mods & macro_mods));
    autocorrect.lagging = false;
    for (uint8_t index = 0u; index < 32u; index++) {
        keys[index] = (uint8_t)((keys[index] & ~macro_keys[index]) | (autocorrect.live[index] & macro_keys[index]));
        typing      = typing || keys[index] != 0u;
        for (uint8_t released = (uint8_t)(autocorrect.live[index] & ~keys[index]), bit = 0u; released && bit < 8u && !autocorrect.lagging; bit++) {
            if ((released & (1u << bit)) && autocorrect_queue_change(AUTOCORRECT_EDGE_UP, (uint8_t)(index * 8u + bit))) autocorrect.live[index] &= (uint8_t)~(1u << bit);
        }
    }
    if (!autocorrect.lagging && mods != autocorrect.live_mods && autocorrect_queue_change(AUTOCORRECT_EDGE_MODS, mods)) autocorrect.live_mods = mods;
    for (uint8_t index = 0u; index < 32u && !autocorrect.lagging; index++) {
        for (uint8_t pressed = (uint8_t)(keys[index] & ~autocorrect.live[index]), bit = 0u; pressed && bit < 8u && !autocorrect.lagging; bit++) {
            if ((pressed & (1u << bit)) && autocorrect_queue_change(AUTOCORRECT_EDGE_DOWN, (uint8_t)(index * 8u + bit))) autocorrect.live[index] |= (uint8_t)(1u << bit);
        }
    }
    memcpy(keys, autocorrect.shown, sizeof(autocorrect.shown));
    // QMK spends a one-shot modifier on the report that carries a key; while
    // the stage supplies the modifiers it spends it here, where the key was
    // read with it.
    if (typing && autocorrect_holding() && get_oneshot_mods()) clear_oneshot_mods();
}

bool noah_typing_stage_mods(uint8_t *mods) {
    if (!autocorrect.synced || !autocorrect_holding()) return false;
    *mods = autocorrect.shown_mods;
    return true;
}

bool noah_typing_stage_defer_macro(uint8_t slot) {
    return autocorrect.synced && autocorrect_holding() && autocorrect_push(AUTOCORRECT_EDGE_MACRO, slot);
}

// A click starts the next word fresh, and ends leading with nothing sent:
// while leading, or with a Leader press queued, in its place among the keys
// held back, so none typed after Leader comes out on its account.
void noah_typing_stage_note_click(void) {
    if ((autocorrect.leading || autocorrect.leaders) && autocorrect_push(AUTOCORRECT_EDGE_CLICK, 0u)) return;
    autocorrect_lead_end();
}

// The stage joins the report path, if it is out of it, by reading the report
// it has missed now, from the Leader key's action: keys already down are read
// before Leader and only what follows it is held. The key runtime hands a tap
// on before the press that decided it, so no later key gets ahead of it.
void noah_typing_stage_leader(keypos_t key_pos) {
    // Its key goes with it, as a key going down carries its own.
    uint8_t key = key_pos.row < MATRIX_ROWS && key_pos.col < MATRIX_COLS ? (uint8_t)(key_pos.row * MATRIX_COLS + key_pos.col + 1u) : AUTOCORRECT_NO_KEY;

    if (!autocorrect_has_leader()) return;
    autocorrect.leaders++;
    if (!autocorrect.synced) send_keyboard_report();
    if (!autocorrect_push(AUTOCORRECT_EDGE_LEADER, key)) autocorrect.leaders--;
}

// While a macro holds a usage, the person's own hold of it is frozen in the
// reports (noah_typing_stage_keys): the host already has the key down, and
// the ledger sends nothing for a second owner. Their press and release are
// read here, where the ledger makes them, and queued like any other key, so
// a tap that begins and ends inside the macro's hold comes out after it.
void noah_typing_stage_note_owners(uint8_t usage, uint16_t owners) {
    uint8_t leases;
    bool    held;

    if (!autocorrect_reading() || !macro_payload_engine_leases(usage, &leases) || leases == 0u) return;
    held = owners > leases;
    if (held == autocorrect_bit(autocorrect.live, usage)) return;
    if (autocorrect_queue_change(held ? AUTOCORRECT_EDGE_DOWN : AUTOCORRECT_EDGE_UP, usage)) autocorrect_set_bit(autocorrect.live, usage, held);
}

// ── Corrections ─────────────────────────────────────────────────────────────

// Held-back keys come out again, from the next pass of the scan.
static void autocorrect_release(void) {
    autocorrect.state = AUTOCORRECT_IDLE;
}

// The word may have been forgotten while this played (a click, a switch
// key): then it stays forgotten, and nothing can be undone.
static void autocorrect_playback_finished(macro_payload_finish_result_t result, void *context) {
    (void)context;
    switch (autocorrect.state) {
        case AUTOCORRECT_ERASING:
            // The macro starts from the scan; an erase that did not finish
            // plays none.
            autocorrect.head_decided = true;
            if (result == MACRO_PAYLOAD_FINISH_SUCCESS) {
                autocorrect.state = AUTOCORRECT_REPLACEMENT_START;
                return;
            }
            break;
        case AUTOCORRECT_UNDOING:
            // The word is on screen as it was typed, and stays that way.
            if (autocorrect.known == AUTOCORRECT_WORD_RESTORING) autocorrect.known = AUTOCORRECT_WORD_LEFT_ALONE;
            break;
        case AUTOCORRECT_LEADER_SENDING:
            // No key waits at the head: the one that sent it was the leader's.
            break;
        default:
            autocorrect.head_decided = true;
            if (autocorrect.known == AUTOCORRECT_WORD_CORRECTING) {
                // A correction that did not finish leaves a word nothing can
                // undo.
                if (result == MACRO_PAYLOAD_FINISH_SUCCESS) autocorrect.known = AUTOCORRECT_WORD_CORRECTED;
                else autocorrect_forget(false);
            }
            break;
    }
    autocorrect_release();
}

// Types `count` characters after erasing `erase`, as `state`. The keys the
// host saw down go up with the playback's neutral report, and stay out until
// released.
static bool autocorrect_play(autocorrect_state_t state, uint8_t erase, const uint16_t *characters, uint8_t count) {
    if (macro_slot_provider_start_correction(erase, characters, count, NOAH_AUTOCORRECT_PACE_MS, autocorrect_playback_finished) != MACRO_PAYLOAD_START_STARTED) return false;
    memset(autocorrect.shown, 0, sizeof(autocorrect.shown));
    autocorrect.watched = 0u;
    autocorrect.state   = state;
    return true;
}

// The case the correction takes, judged on the typo as the host shows it.
static autocorrect_form_t autocorrect_form(const uint16_t *typed, uint8_t length, const uint16_t *correction, uint8_t correction_length) {
    uint8_t  capitals = 0u, smalls = 0u;
    uint16_t capital;

    for (uint8_t index = 0u; index < length; index++) {
        if (autocorrect_is_capital(typed[index])) capitals++;
        else if (autocorrect_capital(typed[index], &capital)) smalls++;
    }
    if (capitals >= 2u && smalls == 0u) return AUTOCORRECT_FORM_CAPITALS;
    if (capitals != 1u || !autocorrect_is_capital(typed[0])) return AUTOCORRECT_FORM_AS_WRITTEN;
    // A correction written with capitals keeps exactly those.
    for (uint8_t index = 0u; index < correction_length; index++)
        if (autocorrect_is_capital(correction[index])) return AUTOCORRECT_FORM_AS_WRITTEN;
    return AUTOCORRECT_FORM_FIRST_CAPITAL;
}

// A list's text as characters, at most one for each of its bytes. No layout
// types a character outside the Basic Multilingual Plane; U+FFFF is none, so
// such a correction, like bytes that are no character, is one nothing can
// type.
static uint8_t autocorrect_decode(const uint8_t *bytes, uint8_t length, uint16_t *characters) {
    uint8_t count = 0u;

    for (uint8_t index = 0u; index < length; count++) {
        uint32_t value = 0xFFFFu;
        uint8_t  width = noah_profile_autocorrect_v1_character(&bytes[index], (uint8_t)(length - index), &value);

        characters[count] = value > 0xFFFFu ? 0xFFFFu : (uint16_t)value;
        index             = (uint8_t)(index + (width ? width : 1u));
    }
    return count;
}

// The word as the correction leaves it: what stays before the typo, the
// correction in its case, what follows the typo. `kept` characters at its
// start are already on screen; `kept` equal to both lengths means the word
// already reads that way. False when this host cannot type the rest, or it is
// more strokes than a correction types.
static bool autocorrect_plan(const autocorrect_choice_t *choice, autocorrect_form_t form, const uint16_t *correction, uint8_t correction_length, uint16_t text[AUTOCORRECT_TEXT_MAX], uint8_t *length, uint8_t *kept) {
    const macro_payload_typing_host_t host      = macro_payload_typing_host();
    bool                              caps_lock = macro_payload_unicode_caps_lock();
    uint8_t                           count     = 0u, same = 0u;
    uint16_t                          strokes;
    uint8_t                           after     = (uint8_t)(choice->start + choice->length);
    uint16_t                          capital, typed;

    for (uint8_t index = 0u; index < choice->start; index++)
        text[count++] = autocorrect.word[index];
    for (uint8_t index = 0u; index < correction_length; index++) {
        uint16_t character = correction[index];
        if ((form == AUTOCORRECT_FORM_CAPITALS || (form == AUTOCORRECT_FORM_FIRST_CAPITAL && index == 0u)) && autocorrect_capital(character, &capital)) character = capital;
        text[count++] = character;
    }
    for (uint8_t index = after; index < autocorrect.length; index++)
        text[count++] = autocorrect.word[index];

    while (same < count && same < autocorrect.length && text[same] == autocorrect.word[same])
        same++;
    strokes = (uint16_t)(autocorrect.length - same);
    for (uint8_t index = same; index < count; index++) {
        uint8_t needed = autocorrect_strokes_for(&host, caps_lock, text[index], &typed);
        if (!needed || strokes + needed > NOAH_AUTOCORRECT_STROKES_MAX) return false;
        strokes = (uint16_t)(strokes + needed);
    }
    *length = count;
    *kept   = same;
    return true;
}

// The characters to send for `characters` to show, under this host's Caps Lock.
static void autocorrect_to_strokes(uint16_t *characters, uint8_t count) {
    const macro_payload_typing_host_t host      = macro_payload_typing_host();
    bool                              caps_lock = macro_payload_unicode_caps_lock();

    for (uint8_t index = 0u; index < count; index++)
        (void)autocorrect_strokes_for(&host, caps_lock, characters[index], &characters[index]);
}

// Whether the chosen typo's correction can be typed, in the case the typo
// was typed in or else as written, and the text it makes.
static bool autocorrect_correction_text(const autocorrect_choice_t *choice, uint16_t text[AUTOCORRECT_TEXT_MAX], uint8_t *length, uint8_t *kept) {
    noah_profile_autocorrect_v1_correction_t stored;
    uint8_t                                 *bytes      = autocorrect_work.bytes;
    uint16_t                                *correction = autocorrect_work.correction;
    uint8_t                                  count;
    autocorrect_form_t                       form;

    if (!noah_profile_autocorrect_v1_correction(noah_active_profile_autocorrect_list(), choice->correction, &stored, bytes) || stored.kind != NOAH_PROFILE_AUTOCORRECT_V1_KIND_TEXT) return false;
    count = autocorrect_decode(bytes, stored.length, correction);
    form  = autocorrect_form(&autocorrect.word[choice->start], choice->length, correction, count);
    if (autocorrect_plan(choice, form, correction, count, text, length, kept)) return true;
    return form != AUTOCORRECT_FORM_AS_WRITTEN && autocorrect_plan(choice, AUTOCORRECT_FORM_AS_WRITTEN, correction, count, text, length, kept);
}

static __attribute__((noinline)) void autocorrect_start_correction(void) {
    uint16_t *text   = autocorrect_work.text;
    uint8_t   length = 0u, kept = 0u;

    // A macro correction: the typo goes, then its macro plays. The macro was
    // found able to play when it was chosen.
    if (autocorrect.choice.found && autocorrect.choice.plays && autocorrect.count <= NOAH_AUTOCORRECT_QUEUE_START_MAX && autocorrect_play(AUTOCORRECT_ERASING, autocorrect.choice.length, NULL, 0u)) {
        noah_autocorrect_feedback_note(NOAH_AUTOCORRECT_FEEDBACK_MACRO);
        return;
    }
    // With too much already waiting, the typo is left as typed rather than
    // risking a key that does not fit the queue.
    if (autocorrect.choice.found && !autocorrect.choice.plays && !autocorrect.choice.unchanged && autocorrect.count <= NOAH_AUTOCORRECT_QUEUE_START_MAX && autocorrect_correction_text(&autocorrect.choice, text, &length, &kept)) {
        autocorrect_to_strokes(&text[kept], (uint8_t)(length - kept));
        if (autocorrect_play(AUTOCORRECT_CORRECTING, (uint8_t)(autocorrect.length - kept), &text[kept], (uint8_t)(length - kept))) {
            autocorrect.known = AUTOCORRECT_WORD_CORRECTING;
            autocorrect.kept  = kept;
            autocorrect.typed = (uint8_t)(length - kept);
            noah_autocorrect_feedback_note(NOAH_AUTOCORRECT_FEEDBACK_TEXT);
            return;
        }
    }
    autocorrect.head_decided = true;
    autocorrect_release();
}

// A candidate takes the word's choice when the keyboard can type it. A macro
// correction is one for the whole word, with nothing typed after it that the
// erase would take along, and a macro that is there and can play on this host.
static void autocorrect_consider(uint16_t correction, uint8_t start, uint8_t length, bool whole_word) {
    autocorrect_choice_t                     candidate = {.correction = correction, .start = start, .length = length, .found = true};
    noah_profile_autocorrect_v1_correction_t stored;
    uint8_t                                  count, kept;

    // A correction that fires only after the leader never fires as a word
    // ends (D-F71).
    if (!noah_profile_autocorrect_v1_correction(noah_active_profile_autocorrect_list(), correction, &stored, NULL) || stored.trigger == NOAH_PROFILE_AUTOCORRECT_V1_TRIGGER_LEADER) return;
    if (stored.kind == NOAH_PROFILE_AUTOCORRECT_V1_KIND_MACRO) {
        if (!whole_word || start + length != autocorrect.length || !noah_profile_macro_can_play((uint16_t)(QK_MACRO + stored.macro))) return;
        candidate.plays    = true;
        candidate.macro    = (uint8_t)stored.macro;
        autocorrect.choice = candidate;
        return;
    }
    if (!autocorrect_correction_text(&candidate, autocorrect_work.text, &count, &kept)) return;
    candidate.unchanged = kept == count && kept == autocorrect.length;
    autocorrect.choice  = candidate;
}

// Looks the finished word up: the whole word first, then the part-of-word
// typos a bounded number a scan. The longest typo wins, and of equal ones the
// first in the list; a whole-word typo beats them all. Its workspace, like
// the other steps' below, stays out of the scan's own frame, which every
// path through the matrix scan stands on.
static __attribute__((noinline)) void autocorrect_lookup(void) {
    const noah_profile_autocorrect_v1_list_t *list = noah_active_profile_autocorrect_list();
    noah_profile_autocorrect_v1_typo_t        typo;
    uint16_t                                  folded[NOAH_AUTOCORRECT_WORD_MAX], part[NOAH_PROFILE_AUTOCORRECT_V1_TEXT_MAX];
    uint8_t                                   bytes[NOAH_PROFILE_AUTOCORRECT_V1_TEXT_MAX];
    uint8_t                                   start, length = autocorrect_core(&start);
    uint16_t                                  end;

    // A list published since the lookup's last step has other rows: what was
    // compared and chosen so far belongs to the old one, so it starts over.
    if (autocorrect.lookup_list != noah_active_profile_autocorrect_publication()) {
        autocorrect.lookup_list     = noah_active_profile_autocorrect_publication();
        autocorrect.lookup_position = 0u;
        autocorrect.choice.found    = false;
    }
    if (!length || autocorrect.known != AUTOCORRECT_WORD_FOLLOWED) {
        autocorrect.choice.found = false;
        autocorrect_start_correction();
        return;
    }
    for (uint8_t index = 0u; index < length; index++)
        folded[index] = autocorrect_folded(autocorrect.word[start + index]);

    if (autocorrect.lookup_position == 0u) {
        uint8_t size = autocorrect_folded_bytes(folded, length, bytes);
        if (size && noah_profile_autocorrect_v1_find(list, bytes, size, &typo) && typo.match == NOAH_PROFILE_AUTOCORRECT_V1_MATCH_WHOLE_WORD) {
            autocorrect_consider(typo.correction, start, length, true);
            if (autocorrect.choice.found) {
                autocorrect_start_correction();
                return;
            }
        }
    }

    end = list->part_typos - autocorrect.lookup_position > NOAH_AUTOCORRECT_LOOKUP_STEP ? (uint16_t)(autocorrect.lookup_position + NOAH_AUTOCORRECT_LOOKUP_STEP) : list->part_typos;
    for (; autocorrect.lookup_position < end; autocorrect.lookup_position++) {
        uint8_t count, at;

        if (!noah_profile_autocorrect_v1_part_at(list, autocorrect.lookup_position, &typo, bytes)) continue;
        count = autocorrect_decode(bytes, typo.length, part);
        if (count > length || (autocorrect.choice.found && count <= autocorrect.choice.length)) continue;
        // Where in the word this typo may sit: its start, its end, or the
        // first place it is found.
        at = typo.match == NOAH_PROFILE_AUTOCORRECT_V1_MATCH_END ? (uint8_t)(length - count) : 0u;
        for (uint8_t last = typo.match == NOAH_PROFILE_AUTOCORRECT_V1_MATCH_ANYWHERE ? (uint8_t)(length - count) : at; at <= last; at++) {
            if (memcmp(&folded[at], part, count * sizeof(part[0])) != 0) continue;
            autocorrect_consider(typo.correction, (uint8_t)(start + at), count, false);
            break;
        }
    }
    if (autocorrect.lookup_position >= list->part_typos) autocorrect_start_correction();
}

// Backspace right after a correction: the ending character and what the
// correction typed go, and the word comes back as it was typed. The
// Backspace itself never reaches the host. When the word was forgotten since
// the Backspace was read, or this host cannot type it back, it is an ordinary
// Backspace, read again as one.
static __attribute__((noinline)) void autocorrect_start_undo(void) {
    const macro_payload_typing_host_t host      = macro_payload_typing_host();
    bool                              caps_lock = macro_payload_unicode_caps_lock();
    uint16_t                          text[NOAH_AUTOCORRECT_WORD_MAX];
    // Only a word still undoable has the characters the count names.
    bool    typeable = autocorrect.known == AUTOCORRECT_WORD_UNDOABLE && autocorrect.kept <= autocorrect.length;
    uint8_t count    = typeable ? (uint8_t)(autocorrect.length - autocorrect.kept) : 0u;

    for (uint8_t index = 0u; index < count; index++)
        typeable = typeable && autocorrect_strokes_for(&host, caps_lock, autocorrect.word[autocorrect.kept + index], &text[index]) != 0u;
    if (typeable && autocorrect_play(AUTOCORRECT_UNDOING, (uint8_t)(autocorrect.typed + 1u), text, count)) {
        autocorrect.known = AUTOCORRECT_WORD_RESTORING;
        autocorrect_pop();
        noah_autocorrect_feedback_note(NOAH_AUTOCORRECT_FEEDBACK_UNDO);
        return;
    }
    autocorrect_forget(false);
    autocorrect_release();
}

static void autocorrect_start_macro(void) {
    uint8_t slot = autocorrect.queue[autocorrect.head].value;

    autocorrect_pop();
    autocorrect_forget(false);
    if (noah_profile_macro_start((uint16_t)(QK_MACRO + slot))) autocorrect.state = AUTOCORRECT_MACRO_PLAYING;
    else autocorrect_release();
}

// The typo is erased: its macro plays, isolated as a text correction is, with
// the ending key and every key since still held back behind it.
static void autocorrect_start_replacement(void) {
    autocorrect_forget(false);
    if (noah_profile_macro_start_replacement((uint16_t)(QK_MACRO + autocorrect.choice.macro))) autocorrect.state = AUTOCORRECT_REPLACEMENT_PLAYING;
    else autocorrect_release();
}

// Sends what the leader matched (D-F71): text typed as written, through the
// host layout, with nothing to erase since nothing reached the host, or the
// macro it names, played as a replacement's is. One this host cannot type,
// or a macro that cannot play, is passed over and nothing is sent, as is
// anything with more than a replacement may start behind waiting.
static void autocorrect_lead_send(uint16_t correction) {
    const macro_payload_typing_host_t        host      = macro_payload_typing_host();
    bool                                     caps_lock = macro_payload_unicode_caps_lock();
    noah_profile_autocorrect_v1_correction_t stored;
    uint16_t                                *text    = autocorrect_work.text;
    uint16_t                                 strokes = 0u;
    uint8_t                                  count;

    autocorrect_lead_end();
    if (autocorrect.count > NOAH_AUTOCORRECT_QUEUE_START_MAX || !noah_profile_autocorrect_v1_correction(noah_active_profile_autocorrect_list(), correction, &stored, autocorrect_work.bytes)) return;
    if (stored.kind == NOAH_PROFILE_AUTOCORRECT_V1_KIND_MACRO) {
        if (noah_profile_macro_can_play((uint16_t)(QK_MACRO + stored.macro)) && noah_profile_macro_start_replacement((uint16_t)(QK_MACRO + stored.macro))) {
            autocorrect.state = AUTOCORRECT_REPLACEMENT_PLAYING;
            noah_autocorrect_feedback_note(NOAH_AUTOCORRECT_FEEDBACK_MACRO);
        }
        return;
    }
    count = autocorrect_decode(autocorrect_work.bytes, stored.length, text);
    for (uint8_t index = 0u; index < count; index++) {
        uint8_t needed = autocorrect_strokes_for(&host, caps_lock, text[index], &text[index]);
        if (!needed || strokes + needed > NOAH_AUTOCORRECT_STROKES_MAX) return;
        strokes = (uint16_t)(strokes + needed);
    }
    if (autocorrect_play(AUTOCORRECT_LEADER_SENDING, 0u, text, count)) noah_autocorrect_feedback_note(NOAH_AUTOCORRECT_FEEDBACK_TEXT);
}

// What the leader holds against the typed forms that fire after the leader. One it is
// exactly is sent at once when no longer one begins with it, and on Enter or
// the timeout (`finishing`) whatever begins with it. Held characters that
// begin none end leading with nothing sent; anything else waits for more.
static __attribute__((noinline)) void autocorrect_lead_match(bool finishing) {
    noah_profile_autocorrect_v1_leader_t found = {0};
    uint8_t                              bytes[NOAH_PROFILE_AUTOCORRECT_V1_TEXT_MAX];
    uint8_t                              size = autocorrect_folded_bytes(autocorrect.word, autocorrect.length, bytes);

    autocorrect_release();
    if (size && !noah_profile_autocorrect_v1_leader(noah_active_profile_autocorrect_list(), bytes, size, &found)) found = (noah_profile_autocorrect_v1_leader_t){0};
    if (found.exact && (finishing || !found.longer)) {
        autocorrect_lead_send(found.typo.correction);
    } else if (finishing || !found.longer) {
        autocorrect_lead_end();
    }
}

// A key held until the host repeats it types characters the keyboard does not
// see. After a word end that only costs the undo; inside a word, the word.
static void autocorrect_watch_hold(uint32_t now) {
    if (!autocorrect_bit(autocorrect.shown, autocorrect.watched)) {
        autocorrect.watched = 0u;
    } else if (!autocorrect.watch_started) {
        autocorrect.watch_started = true;
        autocorrect.watched_at    = now;
    } else if (now - autocorrect.watched_at >= NOAH_AUTOCORRECT_HOLD_MS) {
        autocorrect.watched = 0u;
        if (autocorrect.watched_end) autocorrect_end_undo();
        else autocorrect_forget(true);
    }
}

// What the switches say now, read from the scan so a change takes effect
// between two keys and never in the middle of one.
static void autocorrect_read_switches(void) {
    bool wanted = autocorrect_wanted();

    if (autocorrect.resumed) {
        autocorrect.resumed = false;
        autocorrect_forget(true);
    }
    if (wanted != autocorrect.on) {
        autocorrect.on = wanted;
        if (!wanted) autocorrect_forget(false);
    }
    if (autocorrect_switch_override() != autocorrect.allowed) {
        // Switched by key in the middle of a word, that word is left alone.
        // Anywhere else the next word starts fresh, and a correction from
        // before the switch is not undone after it.
        autocorrect.allowed = !autocorrect.allowed;
        autocorrect_forget((autocorrect.known == AUTOCORRECT_WORD_FOLLOWED || autocorrect.known == AUTOCORRECT_WORD_LEFT_ALONE) && autocorrect.length != 0u);
    }
    // A macro's text is never typing: whatever it types, the next word
    // starts fresh.
    if (autocorrect.state == AUTOCORRECT_IDLE && !macro_payload_engine_idle()) autocorrect_forget(false);
}

// A correction being typed, or the macro a correction plays, stops once the
// queue is nearly full, so the queue can empty while there is still room for
// the changes that arrive as it stops.
static void autocorrect_stop_before_full(void) {
    if (autocorrect.count < NOAH_AUTOCORRECT_QUEUE_STOP_AT) return;
    switch (autocorrect.state) {
        case AUTOCORRECT_CORRECTING:
        case AUTOCORRECT_UNDOING:
        case AUTOCORRECT_ERASING:
        case AUTOCORRECT_REPLACEMENT_PLAYING:
        case AUTOCORRECT_LEADER_SENDING:
            (void)macro_payload_engine_cancel();
            break;
        default:
            break;
    }
}

void noah_autocorrect_scan(void) {
    bool changed = false;

    // A key is noted and its report sent within one key event or action, so
    // by the scan the note names nothing still to come.
    noah_typing_stage_noted_key = autocorrect_no_key;
    // Read while out of the path too: the answer is what brings the stage in.
    autocorrect_read_list();
    if (!autocorrect.synced) return;
    autocorrect_read_switches();
    autocorrect_stop_before_full();
    switch (autocorrect.state) {
        case AUTOCORRECT_LOOKUP:
            autocorrect_lookup();
            break;
        case AUTOCORRECT_UNDO_START:
            autocorrect_start_undo();
            break;
        case AUTOCORRECT_MACRO_START:
            autocorrect_start_macro();
            break;
        case AUTOCORRECT_REPLACEMENT_START:
            autocorrect_start_replacement();
            break;
        case AUTOCORRECT_LEADER_MATCH:
            autocorrect_lead_match(false);
            break;
        case AUTOCORRECT_LEADER_ENTER:
            autocorrect_lead_match(true);
            break;
        case AUTOCORRECT_REPLACEMENT_PLAYING:
        case AUTOCORRECT_MACRO_PLAYING:
            if (macro_payload_engine_idle()) autocorrect_release();
            break;
        default:
            break;
    }
    if (autocorrect.state != AUTOCORRECT_IDLE) return;
    // The leader's timeout, from its last key once nothing waits: what is
    // held is sent if it is a typed form that fires after the leader, on the
    // Leader key that began leading, since no key ended it (D-F72).
    if (autocorrect.leading && !autocorrect.count && timer_elapsed32(autocorrect.leader_at) >= noah_setting(NOAH_SETTING_LEADER_TIMEOUT, AUTOCORRECT_LEADER_TIMEOUT_MS)) {
        noah_autocorrect_feedback_key_of_leading();
        autocorrect_lead_match(true);
        if (autocorrect.state != AUTOCORRECT_IDLE) return;
    }
    if (autocorrect.watched) autocorrect_watch_hold(timer_read32());
    changed = autocorrect_pump();
    // A change waiting for room in the queue is read again from the report.
    if (changed || autocorrect.lagging) send_keyboard_report();
}

void noah_autocorrect_init(void) {
    // No report has gone out: the host has no key down and no word begun.
    autocorrect                 = (autocorrect_t){.synced = true, .allowed = true};
    autocorrect_words.read      = false;
    autocorrect_words.fires     = false;
    noah_typing_stage_noted_key = autocorrect_no_key;
    noah_autocorrect_feedback_reset();
}
