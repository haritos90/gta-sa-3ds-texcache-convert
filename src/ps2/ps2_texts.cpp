#include "ps2_texts.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <set>
#include <sstream>

namespace Ps2 {

namespace {

const uint8_t kDefaultGxtHeader[4] = {
    static_cast<uint8_t>(kGxtVersion & 0xFFu),
    static_cast<uint8_t>((kGxtVersion >> 8) & 0xFFu),
    static_cast<uint8_t>(kGxtBits & 0xFFu),
    static_cast<uint8_t>((kGxtBits >> 8) & 0xFFu),
};

// Maps Latin-1 code points 0x80..0xFF to single-byte GXT font indices.
const uint8_t kForeignTable[128] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xB0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xB1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x5F, 0x00, 0x00, 0x00, 0x00, 0xAF,
    0x80, 0x81, 0x82, 0x00, 0x83, 0x00, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D,
    0x00, 0xAD, 0x8E, 0x8F, 0x90, 0x00, 0x91, 0x00, 0x00, 0x92, 0x93, 0x94, 0x95, 0x00, 0x00, 0x96,
    0x97, 0x98, 0x99, 0x00, 0x9A, 0x00, 0x9B, 0x9C, 0x9D, 0x9E, 0x9F, 0xA0, 0xA1, 0xA2, 0xA3, 0xA4,
    0x00, 0xAE, 0xA5, 0xA6, 0xA7, 0x00, 0xA8, 0x00, 0x00, 0xA9, 0xAA, 0xAB, 0xAC, 0x00, 0x00, 0x00,
};

struct ButtonOverride {
    const char *table;
    uint32_t keyCrc;
    char button;
    const char *action;
};

// Sorted alphabetically for binary search during token inspection and remapping.
const char *const kValidControllerActions[] = {
    "CAMERA_CHANGE_VIEW_ALL_SITUATIONS",
    "CONVERSATION_NO",
    "CONVERSATION_YES",
    "GO_BACK",
    "GO_FORWARD",
    "GO_LEFT",
    "GO_RIGHT",
    "GROUP_CONTROL_BWD",
    "GROUP_CONTROL_FWD",
    "NETWORK_TALK",
    "PED_1RST_PERSON_LOOK_DOWN",
    "PED_1RST_PERSON_LOOK_LEFT",
    "PED_1RST_PERSON_LOOK_RIGHT",
    "PED_1RST_PERSON_LOOK_UP",
    "PED_ANSWER_PHONE",
    "PED_CENTER_CAMERA_BEHIND_PLAYER",
    "PED_CYCLE_TARGET_LEFT",
    "PED_CYCLE_TARGET_RIGHT",
    "PED_CYCLE_WEAPON_LEFT",
    "PED_CYCLE_WEAPON_RIGHT",
    "PED_DUCK",
    "PED_FIREWEAPON",
    "PED_FIREWEAPON_ALT",
    "PED_JUMPING",
    "PED_LOCK_TARGET",
    "PED_LOOKBEHIND",
    "PED_SNIPER_ZOOM_IN",
    "PED_SNIPER_ZOOM_OUT",
    "PED_SPRINT",
    "SHOW_MOUSE_POINTER_TOGGLE",
    "SNEAK_ABOUT",
    "SWITCH_DEBUG_CAM_ON",
    "TAKE_SCREEN_SHOT",
    "TOGGLE_DPAD",
    "TOGGLE_SUBMISSIONS",
    "VEHICLE_ACCELERATE",
    "VEHICLE_BRAKE",
    "VEHICLE_ENTER_EXIT",
    "VEHICLE_FIREWEAPON",
    "VEHICLE_FIREWEAPON_ALT",
    "VEHICLE_HANDBRAKE",
    "VEHICLE_HORN",
    "VEHICLE_LOOKBEHIND",
    "VEHICLE_LOOKLEFT",
    "VEHICLE_LOOKRIGHT",
    "VEHICLE_MOUSELOOK",
    "VEHICLE_RADIO_STATION_DOWN",
    "VEHICLE_RADIO_STATION_UP",
    "VEHICLE_STEERDOWN",
    "VEHICLE_STEERLEFT",
    "VEHICLE_STEERRIGHT",
    "VEHICLE_STEERUP",
    "VEHICLE_TURRETDOWN",
    "VEHICLE_TURRETLEFT",
    "VEHICLE_TURRETRIGHT",
    "VEHICLE_TURRETUP",
};

// Sorted by table name, key CRC32, and normalized button symbol.
const ButtonOverride kEntryButtonOverrides[] = {
    {"BCRASH1", 0xE9C102BAu, 'm', "PED_SNIPER_ZOOM_IN"},
    {"BCRASH1", 0xE9C102BAu, 'v', "PED_SNIPER_ZOOM_OUT"},
    {"BOAT", 0x1CE0A31Au, 'x', "VEHICLE_ACCELERATE"},
    {"BOAT", 0x51C58D5Du, '<', "GO_LEFT"},
    {"BOAT", 0x51C58D5Du, '>', "GO_RIGHT"},
    {"BOAT", 0x9A845154u, 'j', "VEHICLE_HANDBRAKE"},
    {"BOAT", 0x9A845154u, 'x', "VEHICLE_ACCELERATE"},
    {"BOAT", 0x9DE9954Du, 'j', "VEHICLE_HANDBRAKE"},
    {"BOAT", 0xB1A90297u, 'q', "VEHICLE_BRAKE"},
    {"BOAT", 0xB1A90297u, 'x', "VEHICLE_ACCELERATE"},
    {"BOAT", 0xB6C4C68Eu, 'q', "VEHICLE_BRAKE"},
    {"BOAT", 0xC1C3F618u, 'x', "VEHICLE_ACCELERATE"},
    {"BOAT", 0xEAEEA5DBu, 'x', "VEHICLE_ACCELERATE"},
    {"BS", 0x0B2AD20Cu, 'o', "PED_SPRINT"},
    {"BS", 0x74AFE4A9u, 'x', "VEHICLE_ACCELERATE"},
    {"BS", 0x7C2DE29Au, 'x', "VEHICLE_ENTER_EXIT"},
    {"BS", 0xE2497739u, '<', "GO_LEFT"},
    {"BS", 0xE2497739u, '>', "GO_RIGHT"},
    {"BS", 0xEDA6B513u, 'x', "VEHICLE_ACCELERATE"},
    {"BS", 0xFB1E3B69u, 'q', "VEHICLE_BRAKE"},
    {"BS", 0xFDD5F982u, 'q', "VEHICLE_BRAKE"},
    {"BS", 0xFDD5F982u, 'x', "VEHICLE_ACCELERATE"},
    {"BS", 0xFF9347DBu, 'j', "VEHICLE_HANDBRAKE"},
    {"CASINO9", 0xB673699Cu, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"CASINO9", 0xB673699Cu, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"CASINO9", 0xC174590Au, 'A', "PED_DUCK"},
    {"DS", 0x229830B4u, 'o', "PED_SPRINT"},
    {"DS", 0x25F5F4ADu, '<', "GO_LEFT"},
    {"DS", 0x52F2C43Bu, '>', "GO_RIGHT"},
    {"DS", 0x584564F2u, 'q', "VEHICLE_BRAKE"},
    {"DS", 0x67A962A0u, 'j', "VEHICLE_HANDBRAKE"},
    {"DS", 0x74FB7604u, 'x', "VEHICLE_ACCELERATE"},
    {"DS", 0xB5AD5111u, 'q', "VEHICLE_BRAKE"},
    {"DS", 0xB5AD5111u, 'x', "VEHICLE_ACCELERATE"},
    {"DS", 0xBCFCA517u, 'x', "VEHICLE_ENTER_EXIT"},
    {"DS", 0xCBFB9581u, '<', "GO_LEFT"},
    {"DS", 0xCBFB9581u, '>', "GO_RIGHT"},
    {"DSERT5", 0x15C94EAAu, '<', "GO_LEFT"},
    {"DSERT5", 0x15C94EAAu, '>', "GO_RIGHT"},
    {"DSERT5", 0x27464AFCu, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0x2A5B4A36u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0x2D368E2Fu, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0x34CA0743u, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0x43CD37D5u, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0x43CD37D5u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0x44A0F3CCu, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0x62CE7E3Cu, '>', "GO_RIGHT"},
    {"DSERT5", 0x8BADDB09u, 'x', "VEHICLE_ENTER_EXIT"},
    {"DSERT5", 0x95624885u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xADC356F9u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xB0949374u, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0xB3B5A3A1u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"DSERT5", 0xBA5D3173u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xBE4F1B46u, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0xC338EF03u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xC4B29337u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"DSERT5", 0xCDE36731u, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0xDAC4666Fu, 'q', "VEHICLE_BRAKE"},
    {"DSERT5", 0xDAC4666Fu, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xECBEF021u, 'x', "VEHICLE_ACCELERATE"},
    {"DSERT5", 0xF51CA7B4u, '<', "GO_LEFT"},
    {"DSERT5", 0xF51CA7B4u, '>', "GO_RIGHT"},
    {"DSERT5", 0xFBC72F86u, '<', "GO_LEFT"},
    {"DSERT5", 0xFCAAEB9Fu, 'o', "PED_SPRINT"},
    {"DSERT8", 0x025647FFu, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"DSERT8", 0x025647FFu, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"DSERT8", 0x15938EE6u, 'v', "GO_RIGHT"},
    {"DSERT8", 0x6294BE70u, 'm', "GO_LEFT"},
    {"DSERT8", 0xFB9DEFCAu, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"DSERT8", 0xFB9DEFCAu, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"DUAL", 0x177603E5u, '<', "GO_LEFT"},
    {"DUAL", 0x177603E5u, '>', "GO_RIGHT"},
    {"DUAL", 0x60713373u, '<', "GO_LEFT"},
    {"DUAL", 0x60713373u, '>', "GO_RIGHT"},
    {"FARLIE2", 0x15480903u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"FARLIE2", 0xD29FA1B7u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"FIRETRK", 0x12CB2C31u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"FIRETRK", 0x39100C7Au, 'k', "VEHICLE_HORN"},
    {"FIRETRK", 0x62A1D8BEu, 'j', "PED_FIREWEAPON"},
    {"GRAV", 0x9CB3CD98u, '<', "GO_LEFT"},
    {"GRAV", 0x9CB3CD98u, '>', "GO_RIGHT"},
    {"HEIST5", 0x11EE7FF0u, 'k', "PED_FIREWEAPON_ALT"},
    {"INTRO1", 0xCDC2CE10u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"LAFIN1", 0x2E177F69u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"LAFIN1", 0x400B7EBEu, 'k', "PED_FIREWEAPON"},
    {"MAIN", 0x00F29315u, 'j', "VEHICLE_HANDBRAKE"},
    {"MAIN", 0x02B42D4Cu, 'q', "VEHICLE_BRAKE"},
    {"MAIN", 0x0376477Bu, 'x', "VEHICLE_ACCELERATE"},
    {"MAIN", 0x095C8E0Eu, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0x0C9B6BE6u, 'c', "PED_LOOKBEHIND"},
    {"MAIN", 0x0D5227FAu, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0x0F6F7961u, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0x0FD77604u, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"MAIN", 0x150A6D9Fu, '<', "GO_LEFT"},
    {"MAIN", 0x150A6D9Fu, '>', "GO_RIGHT"},
    {"MAIN", 0x2281FC90u, '<', "GO_LEFT"},
    {"MAIN", 0x2281FC90u, '>', "GO_RIGHT"},
    {"MAIN", 0x23CCAF3Cu, 'x', "VEHICLE_ACCELERATE"},
    {"MAIN", 0x2ACDBA9Du, 'k', "VEHICLE_ENTER_EXIT"},
    {"MAIN", 0x3011236Fu, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0x32050311u, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0x32050311u, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0x344EC8D5u, '<', "GO_LEFT"},
    {"MAIN", 0x344EC8D5u, '>', "GO_RIGHT"},
    {"MAIN", 0x4349F843u, 'd', "VEHICLE_STEERDOWN"},
    {"MAIN", 0x4349F843u, 'u', "VEHICLE_STEERUP"},
    {"MAIN", 0x44243C5Au, 'd', "VEHICLE_STEERDOWN"},
    {"MAIN", 0x44243C5Au, 'u', "VEHICLE_STEERUP"},
    {"MAIN", 0x4A01B3E8u, 't', "PED_ANSWER_PHONE"},
    {"MAIN", 0x4D2E14B4u, 'A', "PED_DUCK"},
    {"MAIN", 0x53A65BB3u, 'x', "VEHICLE_ACCELERATE"},
    {"MAIN", 0x566EABD1u, 'k', "PED_CENTER_CAMERA_BEHIND_PLAYER"},
    {"MAIN", 0x5B8A63C4u, 'x', "VEHICLE_ACCELERATE"},
    {"MAIN", 0x5BB97392u, 'k', "PED_FIREWEAPON_ALT"},
    {"MAIN", 0x5D5756C6u, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0x7098679Au, 'k', "VEHICLE_HANDBRAKE"},
    {"MAIN", 0x7410FDEAu, 'm', "PED_SNIPER_ZOOM_IN"},
    {"MAIN", 0x7410FDEAu, 'v', "PED_SNIPER_ZOOM_OUT"},
    {"MAIN", 0x86886BA7u, 'j', "PED_FIREWEAPON"},
    {"MAIN", 0x9AD7AFE8u, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0x9AD7AFE8u, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0x9DBA6BF1u, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"MAIN", 0x9DBA6BF1u, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"MAIN", 0x9F072B55u, 'k', "PED_FIREWEAPON_ALT"},
    {"MAIN", 0x9F935AE6u, 'j', "PED_FIREWEAPON"},
    {"MAIN", 0xA29109B9u, 'k', "VEHICLE_ENTER_EXIT"},
    {"MAIN", 0xA5D7DA99u, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"MAIN", 0xA5D7DA99u, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"MAIN", 0xAA2A5D76u, 'd', "VEHICLE_STEERDOWN"},
    {"MAIN", 0xAA2A5D76u, 'u', "VEHICLE_STEERUP"},
    {"MAIN", 0xAB0C52ABu, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xAD16DB21u, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAIN", 0xB860CAFDu, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0xB860CAFDu, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xBC5F9DFBu, '<', "GO_LEFT"},
    {"MAIN", 0xBC5F9DFBu, '>', "GO_RIGHT"},
    {"MAIN", 0xBCE7FCE1u, 'k', "PED_FIREWEAPON_ALT"},
    {"MAIN", 0xBE5FB0C7u, '<', "GO_LEFT"},
    {"MAIN", 0xBE5FB0C7u, '>', "GO_RIGHT"},
    {"MAIN", 0xCD50440Bu, 'c', "PED_LOOKBEHIND"},
    {"MAIN", 0xD361AB29u, 'A', "PED_DUCK"},
    {"MAIN", 0xD465264Bu, 'o', "PED_ANSWER_PHONE"},
    {"MAIN", 0xD5BD2E16u, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0xD5BD2E16u, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xD79E532Fu, 'A', "VEHICLE_RADIO_STATION_UP"},
    {"MAIN", 0xDA40A9F9u, '<', "GO_LEFT"},
    {"MAIN", 0xDA40A9F9u, '>', "GO_RIGHT"},
    {"MAIN", 0xDB66A624u, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0xDB66A624u, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xDC0B623Du, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0xDD2D6DE0u, 'd', "VEHICLE_STEERDOWN"},
    {"MAIN", 0xDD2D6DE0u, 'u', "VEHICLE_STEERUP"},
    {"MAIN", 0xDD345FBAu, 'd', "GROUP_CONTROL_BWD"},
    {"MAIN", 0xDD345FBAu, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xE0DFD4E9u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"MAIN", 0xE2042589u, '<', "GO_LEFT"},
    {"MAIN", 0xE2042589u, '>', "GO_RIGHT"},
    {"MAIN", 0xEA455D2Bu, 'u', "GROUP_CONTROL_FWD"},
    {"MAIN", 0xED19AC50u, 'k', "PED_FIREWEAPON_ALT"},
    {"MAIN", 0xEEFCF239u, 't', "VEHICLE_HANDBRAKE"},
    {"MAIN", 0xEF56D786u, 'd', "VEHICLE_RADIO_STATION_DOWN"},
    {"MAIN", 0xEF56D786u, 'u', "VEHICLE_RADIO_STATION_UP"},
    {"MAIN", 0xEFF758DEu, 'q', "TOGGLE_SUBMISSIONS"},
    {"MAN_2", 0x9893F270u, 'j', "VEHICLE_HANDBRAKE"},
    {"MAN_2", 0x9893F270u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"MAN_2", 0xB1CE841Du, 'j', "VEHICLE_HANDBRAKE"},
    {"MAN_2", 0xB1CE841Du, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"MAN_2", 0xC6C9B48Bu, 'j', "VEHICLE_HANDBRAKE"},
    {"OTB", 0xBED2EDC0u, '<', "GO_LEFT"},
    {"OTB", 0xBED2EDC0u, '>', "GO_RIGHT"},
    {"QUARRY", 0x28721016u, 'c', "PED_LOOKBEHIND"},
    {"RIOT4", 0x34345B20u, 'k', "PED_FIREWEAPON"},
    {"RIOT4", 0x445EAFAFu, 'k', "PED_FIREWEAPON"},
    {"RYDER3", 0x44B10AABu, 'k', "PED_FIREWEAPON"},
    {"SCRASH2", 0x05F65866u, 'k', "PED_FIREWEAPON_ALT"},
    {"SCRASH2", 0x9B92CDC5u, 'm', "PED_SNIPER_ZOOM_IN"},
    {"SCRASH2", 0x9B92CDC5u, 'v', "PED_SNIPER_ZOOM_OUT"},
    {"SHTR", 0x2EA40236u, '<', "GO_LEFT"},
    {"SHTR", 0x2EA40236u, '>', "GO_RIGHT"},
    {"SMOKE4", 0x488C9922u, 'k', "PED_FIREWEAPON_ALT"},
    {"SMOKE4", 0x4FE15D3Bu, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"SMOKE4", 0xD185C898u, 'A', "PED_DUCK"},
    {"STEAL2", 0x2AF64031u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"STEAL2", 0x2AF64031u, 'x', "VEHICLE_ACCELERATE"},
    {"SWEET2", 0x2FDA51C5u, 'k', "PED_FIREWEAPON_ALT"},
    {"SWEET2", 0xB1BEC466u, 'A', "PED_DUCK"},
    {"SWEET2", 0xB6D3007Fu, 'm', "PED_CYCLE_WEAPON_LEFT"},
    {"SWEET2", 0xB6D3007Fu, 'v', "PED_CYCLE_WEAPON_RIGHT"},
    {"SWEET5", 0x7759D97Au, 'A', "PED_DUCK"},
    {"SWEET6", 0x51064040u, '<', "GO_LEFT"},
    {"SWEET6", 0x51064040u, '>', "GO_RIGHT"},
    {"SWEET6", 0xB865E575u, 'q', "VEHICLE_BRAKE"},
    {"SWEET6", 0xCF62D5E3u, 'x', "VEHICLE_ACCELERATE"},
    {"SWEET7", 0x04F5E15Bu, 'u', "GROUP_CONTROL_FWD"},
    {"SWEET7", 0x2F365B41u, 'd', "GROUP_CONTROL_BWD"},
    {"SWEET7", 0x2F365B41u, 'u', "GROUP_CONTROL_FWD"},
    {"SWEET7", 0x58316BD7u, 'd', "GROUP_CONTROL_BWD"},
    {"SWEET7", 0x58316BD7u, 'u', "GROUP_CONTROL_FWD"},
    {"SWEET7", 0x7471FC0Du, 'd', "GROUP_CONTROL_BWD"},
    {"SWEET7", 0x7471FC0Du, 'u', "GROUP_CONTROL_FWD"},
    {"SWEET7", 0x9A7F9D21u, 'd', "GROUP_CONTROL_BWD"},
    {"SWEET7", 0x9A7F9D21u, 'u', "GROUP_CONTROL_FWD"},
    {"SWEET7", 0xC1383A6Du, 'd', "GROUP_CONTROL_BWD"},
    {"SWEET7", 0xC1383A6Du, 'u', "GROUP_CONTROL_FWD"},
    {"SYN1", 0x09059DB7u, 'm', "PED_SNIPER_ZOOM_IN"},
    {"SYN1", 0x09059DB7u, 'v', "PED_SNIPER_ZOOM_OUT"},
    {"TORENO1", 0x05443829u, 'j', "VEHICLE_HANDBRAKE"},
    {"TORENO1", 0x05443829u, 'k', "VEHICLE_HANDBRAKE"},
    {"TORENO1", 0x20B2E3D8u, 'j', "VEHICLE_HANDBRAKE"},
    {"TORENO1", 0x724308BFu, 'j', "VEHICLE_HANDBRAKE"},
    {"TORENO1", 0x724308BFu, 't', "VEHICLE_HANDBRAKE"},
    {"VALET1", 0xD3A7A3E3u, '<', "GO_LEFT"},
    {"VALET1", 0xD3A7A3E3u, '>', "GO_RIGHT"},
    {"WUZI1", 0x3EDE7380u, '<', "CONVERSATION_YES"},
    {"WUZI1", 0x3EDE7380u, '>', "CONVERSATION_NO"},
    {"ZERO2", 0x17009D37u, 'k', "VEHICLE_FIREWEAPON_ALT"},
    {"ZERO2", 0x592D1582u, 'q', "VEHICLE_BRAKE"},
    {"ZERO2", 0x592D1582u, 'x', "VEHICLE_ACCELERATE"},
    {"ZERO4", 0x248E0ABAu, 'x', "VEHICLE_ACCELERATE"},
    {"ZERO4", 0xE6C0FC4Cu, 'q', "VEHICLE_BRAKE"},
};

// Port-authored replacements for engine keys missing from PlayStation 2 GXT tables.
// Strings use octal UTF-8 escapes so every source compiler emits identical bytes.
const GxtPortTextEntry kPortTexts[] = {
    {"CRED991", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED992", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED993", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED994", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED995", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED996", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"CRED997", {
        "",
        "",
        "",
        "",
        "",
    }},
    {"FEA_AMS", {
        "AUTO TRACK SCAN",
        "SCAN AUTO PISTES",
        "AUTO-TITELSUCHE",
        "SCANSIONE AUTO",
        "ESCANEO AUTOM\303\201TICO",
    }},
    {"FEA_MP3", {
        "CUSTOM TRACKS",
        "PISTES PERSO",
        "EIGENE MUSIK",
        "BRANI PERSONALI",
        "PISTAS PROPIAS",
    }},
    {"FEA_MPM", {
        "PLAYBACK MODE",
        "MODE LECTURE",
        "WIEDERGABEMODUS",
        "MODO RIPRODUZIONE",
        "MODO REPRODUCCI\303\223N",
    }},
    {"FEA_PR1", {
        "RADIO",
        "RADIO",
        "RADIO",
        "RADIO",
        "RADIO",
    }},
    {"FEA_PR2", {
        "SHUFFLE",
        "AL\303\211ATOIRE",
        "ZUF\303\204LLIG",
        "CASUALE",
        "ALEATORIO",
    }},
    {"FEA_PR3", {
        "IN ORDER",
        "S\303\211QUENTIEL",
        "DER REIHE NACH",
        "IN SEQUENZA",
        "EN ORDEN",
    }},
    {"FEA_SCF", {
        "CUSTOM TRACK SCAN FAILED",
        "\303\211CHEC DU SCAN DES PISTES",
        "TITELSUCHE FEHLGESCHLAGEN",
        "SCANSIONE BRANI FALLITA",
        "FALLO AL ESCANEAR PISTAS",
    }},
    {"FEA_SCN", {
        "SCAN CUSTOM TRACKS",
        "SCANNER LES PISTES",
        "EIGENE TITEL SUCHEN",
        "CERCA BRANI PERS.",
        "BUSCAR PISTAS PROPIAS",
    }},
    {"FEA_SCS", {
        "CUSTOM TRACK SCAN COMPLETE",
        "SCAN DES PISTES TERMIN\303\211",
        "TITELSUCHE ABGESCHLOSSEN",
        "SCANSIONE BRANI COMPLETATA",
        "ESCANEO DE PISTAS COMPLETO",
    }},
    {"FEA_SMP", {
        "SCANNING TRACKS...~n~~n~Cancel to stop.",
        "SCAN EN COURS...~n~~n~Annulez pour arr\303\252ter.",
        "SUCHE L\303\204UFT...~n~~n~Zum Abbrechen zur\303\274ck.",
        "SCANSIONE IN CORSO...~n~~n~Annulla per fermare.",
        "ESCANEANDO PISTAS...~n~~n~Cancela para detener.",
    }},
    {"FEA_SUB", {
        "Add audio files to your User Tracks folder to play custom music.",
        "Ajoutez vos fichiers audio dans User Tracks pour jouer votre musique.",
        "Lege Audiodateien in User Tracks ab, um eigene Musik zu h\303\266ren.",
        "Aggiungi file audio in User Tracks per ascoltare la tua musica.",
        "A\303\261ade archivos de audio en User Tracks para o\303\255r tu m\303\272sica.",
    }},
    {"FEA_TIT", {
        "Custom Track Settings",
        "Options pistes perso",
        "Eigene Musik",
        "Opzioni brani pers.",
        "Opciones de pistas",
    }},
    {"FECSTAR", {
        "NUM *",
        "PAV *",
        "NUM *",
        "NUM *",
        "NUM *",
    }},
    {"FEC_ANS", {
        "Action",
        "Action",
        "Aktion",
        "Azione",
        "Acci\303\263n",
    }},
    {"FEC_AST", {
        "*",
        "*",
        "*",
        "*",
        "*",
    }},
    {"FEC_BSP", {
        "BKSP",
        "RETOUR",
        "R\303\234CK",
        "BKSP",
        "RETRO",
    }},
    {"FEC_CLK", {
        "CAPS",
        "VERR MAJ",
        "FESTST.",
        "BLOC MAI.",
        "BLOQ MAY.",
    }},
    {"FEC_CON", {
        "Reply - No",
        "R\303\251ponse - Non",
        "Antwort - Nein",
        "Risposta - No",
        "Responder - No",
    }},
    {"FEC_COY", {
        "Reply - Yes",
        "R\303\251ponse - Oui",
        "Antwort - Ja",
        "Risposta - S\303\254",
        "Responder - S\303\255",
    }},
    {"FEC_DLL", {
        "DEL",
        "SUPPR",
        "ENTF",
        "CANC",
        "SUPR",
    }},
    {"FEC_DOT", {
        "NUM .",
        "PAV .",
        "NUM .",
        "NUM .",
        "NUM .",
    }},
    {"FEC_DWA", {
        "DOWN",
        "BAS",
        "UNTEN",
        "GI\303\231",
        "ABAJO",
    }},
    {"FEC_END", {
        "END",
        "FIN",
        "ENDE",
        "FINE",
        "FIN",
    }},
    {"FEC_ER2", {
        "Some vehicle controls are now unbound. Assign every required action.~n~Return to continue.",
        "Des commandes v\303\251hicule ne sont plus assign\303\251es. V\303\251rifiez-les.~n~Retour pour continuer.",
        "Einige Fahrzeug-Aktionen sind nicht belegt. Bitte alle zuweisen.~n~Zur\303\274ck zum Fortfahren.",
        "Alcuni comandi veicolo non sono assegnati. Controllali tutti.~n~Indietro per continuare.",
        "Faltan controles de veh\303\255culo por asignar. Rev\303\255salos todos.~n~Atr\303\241s para continuar.",
    }},
    {"FEC_ER3", {
        "Some on-foot controls are now unbound. Assign every required action.~n~Return to continue.",
        "Des commandes \303\240 pied ne sont plus assign\303\251es. V\303\251rifiez-les.~n~Retour pour continuer.",
        "Einige Fu\303\237-Aktionen sind nicht belegt. Bitte alle zuweisen.~n~Zur\303\274ck zum Fortfahren.",
        "Alcuni comandi a piedi non sono assegnati. Controllali tutti.~n~Indietro per continuare.",
        "Faltan controles a pie por asignar. Rev\303\255salos todos.~n~Atr\303\241s para continuar.",
    }},
    {"FEC_ERI", {
        "One or more controls are unassigned. Bind every required action.~n~Return to continue.",
        "Au moins une commande est vide. Assignez chaque action.~n~Retour pour continuer.",
        "Mindestens eine Aktion ist unbelegt. Bitte alle zuweisen.~n~Zur\303\274ck zum Fortfahren.",
        "Almeno un comando non \303\250 assegnato. Imposta ogni azione.~n~Indietro per continuare.",
        "Hay controles sin asignar. Configura todas las acciones.~n~Atr\303\241s para continuar.",
    }},
    {"FEC_ETR", {
        "NUM ENT",
        "PAV ENT",
        "NUM EING",
        "NUM INV",
        "NUM ENT",
    }},
    {"FEC_FIA", {
        "Alt Fire",
        "Tir alt.",
        "Sek. Feuer",
        "Fuoco alt.",
        "Fuego alt.",
    }},
    {"FEC_FNC", {
        "F~1~",
        "F~1~",
        "F~1~",
        "F~1~",
        "F~1~",
    }},
    {"FEC_FWS", {
        "NUM /",
        "PAV /",
        "NUM /",
        "NUM /",
        "NUM /",
    }},
    {"FEC_GPB", {
        "Group Back",
        "Groupe arr.",
        "Gruppe zur\303\274ck",
        "Gruppo ind.",
        "Grupo atr\303\241s",
    }},
    {"FEC_GPF", {
        "Group Ahead",
        "Groupe av.",
        "Gruppe vor",
        "Gruppo av.",
        "Grupo adel.",
    }},
    {"FEC_HME", {
        "HOME",
        "D\303\211BUT",
        "POS1",
        "INIZIO",
        "INICIO",
    }},
    {"FEC_HRN", {
        "Horn",
        "Klaxon",
        "Hupe",
        "Clacson",
        "Claxon",
    }},
    {"FEC_IRT", {
        "INS",
        "INSER",
        "EINFG",
        "INS",
        "INS",
    }},
    {"FEC_IVV", {
        "INVERT VERTICAL AIM",
        "INVERSER AXE VERTICAL",
        "VERTIKAL UMKEHREN",
        "INVERTI ASSE VERT.",
        "INVERTIR EJE VERT.",
    }},
    {"FEC_JBO", {
        "BTN ~1~",
        "BTN ~1~",
        "TASTE ~1~",
        "TASTO ~1~",
        "BOT. ~1~",
    }},
    {"FEC_LAL", {
        "L-ALT",
        "ALT G",
        "ALT L",
        "ALT SX",
        "ALT IZQ",
    }},
    {"FEC_LBC", {
        "Hold Look Left and Look Right.",
        "Maintenez Regarder G et D.",
        "Links- und Rechtsblick halten.",
        "Tieni Guarda SX e DX.",
        "Mant\303\251n Mirar izq. y der.",
    }},
    {"FEC_LCT", {
        "L-CTRL",
        "CTRL G",
        "STRG L",
        "CTRL SX",
        "CTRL IZQ",
    }},
    {"FEC_LFA", {
        "LEFT",
        "GAUCHE",
        "LINKS",
        "SINISTRA",
        "IZQUIERDA",
    }},
    {"FEC_LSF", {
        "L-SHIFT",
        "MAJ G",
        "UMSCH L",
        "MAIUSC SX",
        "MAY\303\232S IZQ",
    }},
    {"FEC_LUN", {
        "Could not load save data. The file appears damaged.",
        "Chargement impossible. La sauvegarde est endommag\303\251e.",
        "Laden fehlgeschlagen. Der Spielstand ist besch\303\244digt.",
        "Caricamento fallito. Il salvataggio \303\250 danneggiato.",
        "Error al cargar. La partida est\303\241 da\303\261ada.",
    }},
    {"FEC_LWD", {
        "L-META",
        "M\303\211TA G",
        "META L",
        "META SX",
        "META IZQ",
    }},
    {"FEC_MIN", {
        "NUM -",
        "PAV -",
        "NUM -",
        "NUM -",
        "NUM -",
    }},
    {"FEC_MSH", {
        "AIM SENSITIVITY",
        "SENSIBILIT\303\211 VIS\303\211E",
        "EMPFINDLICHKEIT",
        "SENSIBILIT\303\200 MIRA",
        "SENSIBILIDAD",
    }},
    {"FEC_MSL", {
        "L-CLICK",
        "CLIC G",
        "LINKSKL.",
        "CLIC SX",
        "CLIC IZQ",
    }},
    {"FEC_MSM", {
        "M-CLICK",
        "CLIC M",
        "MITTELKL.",
        "CLIC C",
        "CLIC MED",
    }},
    {"FEC_MSR", {
        "R-CLICK",
        "CLIC D",
        "RECHTSKL.",
        "CLIC DX",
        "CLIC DER",
    }},
    {"FEC_NLK", {
        "NUM LK",
        "VERR NUM",
        "NUM",
        "BLOC NUM",
        "BLOQ NUM",
    }},
    {"FEC_NMN", {
        "NUM ~1~",
        "PAV ~1~",
        "NUM ~1~",
        "NUM ~1~",
        "NUM ~1~",
    }},
    {"FEC_OKK", {
        "OK",
        "OK",
        "OK",
        "OK",
        "OK",
    }},
    {"FEC_PDW", {
        "Walk",
        "Marcher",
        "Gehen",
        "Cammina",
        "Caminar",
    }},
    {"FEC_PGD", {
        "PG DN",
        "PG BAS",
        "BILD AB",
        "PG GI\303\231",
        "AV P\303\201G",
    }},
    {"FEC_PGU", {
        "PG UP",
        "PG HAUT",
        "BILD AUF",
        "PG SU",
        "RE P\303\201G",
    }},
    {"FEC_PLD", {
        "Pitch Up",
        "Cabrer",
        "Nase hoch",
        "Cabra",
        "Elevar",
    }},
    {"FEC_PLS", {
        "NUM +",
        "PAV +",
        "NUM +",
        "NUM +",
        "NUM +",
    }},
    {"FEC_PLU", {
        "Pitch Down",
        "Piquer",
        "Nase runter",
        "Picchia",
        "Bajar",
    }},
    {"FEC_PSB", {
        "PAUSE",
        "PAUSE",
        "PAUSE",
        "PAUSA",
        "PAUSA",
    }},
    {"FEC_QUE", {
        "???",
        "???",
        "???",
        "???",
        "???",
    }},
    {"FEC_RAL", {
        "R-ALT",
        "ALT D",
        "ALT R",
        "ALT DX",
        "ALT DER",
    }},
    {"FEC_RCT", {
        "R-CTRL",
        "CTRL D",
        "STRG R",
        "CTRL DX",
        "CTRL DER",
    }},
    {"FEC_RFA", {
        "RIGHT",
        "DROITE",
        "RECHTS",
        "DESTRA",
        "DERECHA",
    }},
    {"FEC_RSF", {
        "R-SHIFT",
        "MAJ D",
        "UMSCH R",
        "MAIUSC DX",
        "MAY\303\232S DER",
    }},
    {"FEC_RTN", {
        "ENTER",
        "ENTR\303\211E",
        "EINGABE",
        "INVIO",
        "ENTRAR",
    }},
    {"FEC_RTS", {
        "Next Track",
        "Piste suiv.",
        "N\303\244chster Titel",
        "Brano succ.",
        "Sig. pista",
    }},
    {"FEC_RWD", {
        "R-META",
        "M\303\211TA D",
        "META R",
        "META DX",
        "META DER",
    }},
    {"FEC_SFT", {
        "SHIFT",
        "MAJ",
        "UMSCH",
        "MAIUSC",
        "MAY\303\232S",
    }},
    {"FEC_SLC", {
        "Corrupted save file",
        "Sauvegarde corrompue",
        "Besch\303\244digter Spielstand",
        "Salvataggio corrotto",
        "Partida da\303\261ada",
    }},
    {"FEC_SLK", {
        "SCR LK",
        "ARR D\303\211F",
        "ROLLEN",
        "BLOC SC.",
        "BLOQ DES.",
    }},
    {"FEC_SPC", {
        "SPACE",
        "ESPACE",
        "LEER",
        "SPAZIO",
        "ESPACIO",
    }},
    {"FEC_SVU", {
        "Could not save game.",
        "\303\211chec de la sauvegarde.",
        "Speichern fehlgeschlagen.",
        "Salvataggio fallito.",
        "No se pudo guardar.",
    }},
    {"FEC_TAB", {
        "TAB",
        "TAB",
        "TAB",
        "TAB",
        "TAB",
    }},
    {"FEC_TFD", {
        "Special Down",
        "Sp\303\251cial bas",
        "Spezial ab",
        "Speciale gi\303\271",
        "Especial abajo",
    }},
    {"FEC_TFU", {
        "Special Up",
        "Sp\303\251cial haut",
        "Spezial auf",
        "Speciale su",
        "Especial arriba",
    }},
    {"FEC_UPA", {
        "UP",
        "HAUT",
        "OBEN",
        "SU",
        "ARRIBA",
    }},
    {"FEC_VML", {
        "Free Look",
        "Vue libre",
        "Freie Sicht",
        "Vista libera",
        "Vista libre",
    }},
    {"FEC_WRC", {
        "MENU KEY",
        "TOUCHE MENU",
        "MEN\303\234TASTE",
        "TASTO MENU",
        "TECLA MEN\303\232",
    }},
    {"FED_AAS", {
        "ANTIALIASING",
        "ANTICR\303\211NELAGE",
        "KANTENGL\303\204TTUNG",
        "ANTIALIASING",
        "SUAVIZADO",
    }},
    {"FED_FXH", {
        "HIGH",
        "\303\211LEV\303\211",
        "HOCH",
        "ALTO",
        "ALTO",
    }},
    {"FED_FXL", {
        "LOW",
        "BAS",
        "NIEDRIG",
        "BASSO",
        "BAJO",
    }},
    {"FED_FXM", {
        "MEDIUM",
        "MOYEN",
        "MITTEL",
        "MEDIO",
        "MEDIO",
    }},
    {"FED_FXQ", {
        "EFFECTS DETAIL",
        "QUALIT\303\211 EFFETS",
        "EFFEKTDETAILS",
        "QUALIT\303\200 EFFETTI",
        "CALIDAD EFECTOS",
    }},
    {"FED_FXV", {
        "VERY HIGH",
        "TR\303\210S \303\211LEV\303\211",
        "SEHR HOCH",
        "MOLTO ALTO",
        "MUY ALTO",
    }},
    {"FED_GLS", {
        "SAVE PHOTOS",
        "GARDER PHOTOS",
        "FOTOS SPEICHERN",
        "SALVA FOTO",
        "GUARDAR FOTOS",
    }},
    {"FED_MIP", {
        "MIPMAPPING",
        "MIPMAPPING",
        "MIPMAPPING",
        "MIPMAPPING",
        "MIPMAPPING",
    }},
    {"FED_RDP", {
        "Reset these options to their defaults?",
        "R\303\251initialiser ces options par d\303\251faut ?",
        "Einstellungen auf Standard zur\303\274cksetzen?",
        "Ripristinare i valori predefiniti?",
        "\302\277Restaurar los ajustes predeterminados?",
    }},
    {"FED_RES", {
        "RESOLUTION",
        "R\303\211SOLUTION",
        "AUFL\303\226SUNG",
        "RISOLUZIONE",
        "RESOLUCI\303\223N",
    }},
    {"FEH_BPO", {
        "CONFIRM - BACK",
        "VALIDER - RETOUR",
        "BEST\303\204TIGEN - ZUR\303\234CK",
        "CONFERMA - INDIETRO",
        "CONFIRMAR - ATR\303\201S",
    }},
    {"FEH_JMP", {
        "CONFIRM - OPEN MENU",
        "VALIDER - OUVRIR",
        "BEST\303\204TIGEN - \303\226FFNEN",
        "CONFERMA - APRI",
        "CONFIRMAR - ABRIR",
    }},
    {"FEH_MPB", {
        "UP/DOWN - SELECT~n~CONFIRM - TOGGLE",
        "HAUT/BAS - CHOISIR~n~VALIDER - BASCULER",
        "OBEN/UNTEN - W\303\204HLEN~n~BEST\303\204TIGEN - \303\204NDERN",
        "SU/GI\303\231 - SCEGLI~n~CONFERMA - CAMBIA",
        "ARRIBA/ABAJO - ELEGIR~n~CONFIRMAR - CAMBIAR",
    }},
    {"FEH_MPH", {
        "MOVE - PAN MAP~n~ZOOM IN/OUT~n~LEGEND / TARGET / BLIPS~n~BACK - RETURN",
        "BOUGER - CARTE~n~ZOOM +/-~n~L\303\211GENDE / CIBLE / IC\303\224NES~n~RETOUR - QUITTER",
        "BEWEGEN - KARTE~n~ZOOM +/-~n~LEGENDE / ZIEL / SYMBOLE~n~ZUR\303\234CK",
        "MUOVI - MAPPA~n~ZOOM +/-~n~LEGENDA / META / ICONE~n~INDIETRO",
        "MOVER - MAPA~n~ZOOM +/-~n~LEYENDA / MARCA / ICONOS~n~ATR\303\201S",
    }},
    {"FEH_SNC", {
        "CONFIRM - SCAN TRACKS",
        "VALIDER - SCANNER",
        "BEST\303\204TIGEN - SUCHEN",
        "CONFERMA - SCANSIONA",
        "CONFIRMAR - ESCANEAR",
    }},
    {"FEH_SSA", {
        "UP/DOWN - SCROLL~n~SAVE STATS",
        "HAUT/BAS - D\303\211FILER~n~SAUVER STATS",
        "OBEN/UNTEN - SCROLLEN~n~STATS SPEICHERN",
        "SU/GI\303\231 - SCORRI~n~SALVA STATS",
        "ARRIBA/ABAJO - MOVER~n~GUARDAR STATS",
    }},
    {"FEJ_INA", {
        "INVERT LEFT STICK",
        "INV. STICK GAUCHE",
        "LINKEN STICK UMK.",
        "INV. STICK SX",
        "INV. STICK IZQ.",
    }},
    {"FEJ_INX", {
        "INVERT LEFT X",
        "INV. STICK G X",
        "LINKS X UMKEHREN",
        "INV. STICK SX X",
        "INV. IZQ. X",
    }},
    {"FEJ_INY", {
        "INVERT LEFT Y",
        "INV. STICK G Y",
        "LINKS Y UMKEHREN",
        "INV. STICK SX Y",
        "INV. IZQ. Y",
    }},
    {"FEJ_RNA", {
        "INVERT RIGHT STICK",
        "INV. STICK DROIT",
        "RECHTEN STICK UMK.",
        "INV. STICK DX",
        "INV. STICK DER.",
    }},
    {"FEJ_RNX", {
        "INVERT RIGHT X",
        "INV. STICK D X",
        "RECHTS X UMKEHREN",
        "INV. STICK DX X",
        "INV. DER. X",
    }},
    {"FEJ_RNY", {
        "INVERT RIGHT Y",
        "INV. STICK D Y",
        "RECHTS Y UMKEHREN",
        "INV. STICK DX Y",
        "INV. DER. Y",
    }},
    {"FEJ_TIT", {
        "Pad Settings",
        "Manette",
        "Controller",
        "Controller",
        "Mando",
    }},
    {"FEM_FRM", {
        "FRAME LIMIT",
        "LIMITE FPS",
        "FRAMELIMIT",
        "LIMITE FPS",
        "L\303\215MITE FPS",
    }},
    {"FEM_LOD", {
        "VIEW DISTANCE",
        "DISTANCE VUE",
        "SICHTWEITE",
        "DISTANZA VISIVA",
        "DIST. VISI\303\223N",
    }},
    {"FEM_MM", {
        "Main Menu",
        "Menu principal",
        "Hauptmen\303\274",
        "Menu principale",
        "Men\303\272 principal",
    }},
    {"FEQ_SRE", {
        "Quit now? Unsaved progress will be lost.",
        "Quitter maintenant ? Les progr\303\250s non sauv\303\251s seront perdus.",
        "Wirklich beenden? Ungespeicherter Fortschritt geht verloren.",
        "Uscire ora? I progressi non salvati andranno persi.",
        "\302\277Salir ahora? Se perder\303\241 el progreso sin guardar.",
    }},
    {"FEQ_SRW", {
        "Exit the game now?",
        "Quitter le jeu ?",
        "Spiel jetzt beenden?",
        "Vuoi uscire dal gioco?",
        "\302\277Salir del juego?",
    }},
    {"FESZ_QQ", {
        "Start a fresh game now?",
        "Commencer une nouvelle partie ?",
        "Ein neues Spiel beginnen?",
        "Iniziare una nuova partita?",
        "\302\277Empezar una partida nueva?",
    }},
    {"FES_CMI", {
        "LAST MISSION",
        "DERNI\303\210RE MISSION",
        "LETZTE MISSION",
        "ULTIMA MISSIONE",
        "\303\232LTIMA MISI\303\223N",
    }},
    {"FES_DAT", {
        "DATE",
        "DATE",
        "DATUM",
        "DATA",
        "FECHA",
    }},
    {"FES_LCG", {
        "Load this saved game?",
        "Charger cette sauvegarde ?",
        "Diesen Spielstand laden?",
        "Caricare questo salvataggio?",
        "\302\277Cargar esta partida?",
    }},
    {"FET_APP", {
        "CONFIRM - APPLY CHANGE",
        "VALIDER - APPLIQUER",
        "BEST\303\204TIGEN - \303\234BERNEHMEN",
        "CONFERMA - APPLICA",
        "CONFIRMAR - APLICAR",
    }},
    {"FET_CIG", {
        "CLEAR - UNBIND~n~CONFIRM - REBIND",
        "EFFACER - VIDER~n~VALIDER - ASSIGNER",
        "L\303\226SCHEN - LEEREN~n~BEST\303\204TIGEN - BELEGEN",
        "CANCELLA - LIBERA~n~CONFERMA - ASSEGNA",
        "BORRAR - LIMPIAR~n~CONFIRMAR - ASIGNAR",
    }},
    {"FET_CTL", {
        "Controls",
        "Commandes",
        "Steuerung",
        "Comandi",
        "Controles",
    }},
    {"FET_DEF", {
        "Reset Defaults",
        "Par d\303\251faut",
        "Standardwerte",
        "Valori predefiniti",
        "Predeterminados",
    }},
    {"FET_EIG", {
        "THIS ACTION CANNOT BE CHANGED",
        "ACTION NON MODIFIABLE",
        "AKTION NICHT \303\204NDERBAR",
        "AZIONE NON MODIFICABILE",
        "NO SE PUEDE CAMBIAR",
    }},
    {"FET_HRD", {
        "DEFAULTS RESTORED",
        "VALEURS PAR D\303\211FAUT",
        "STANDARD WIEDERHERGESTELLT",
        "PREDEFINITI RIPRISTINATI",
        "AJUSTES RESTAURADOS",
    }},
    {"FET_MFL", {
        "MOUSE FLIGHT",
        "VOL \303\200 LA SOURIS",
        "MAUSFLUG",
        "VOLO CON MOUSE",
        "VUELO CON RAT\303\223N",
    }},
    {"FET_MIG", {
        "LEFT / RIGHT - ADJUST",
        "GAUCHE / DROITE - R\303\211GLER",
        "LINKS / RECHTS - ANPASSEN",
        "SINISTRA / DESTRA - REGOLA",
        "IZQ. / DER. - AJUSTAR",
    }},
    {"FET_MST", {
        "MOUSE STEERING",
        "DIRECTION SOURIS",
        "MAUSLENKUNG",
        "STERZO MOUSE",
        "GIRO CON RAT\303\223N",
    }},
    {"FET_OPT", {
        "Options",
        "Options",
        "Optionen",
        "Opzioni",
        "Opciones",
    }},
    {"FET_PAU", {
        "Paused",
        "Pause",
        "Pause",
        "Pausa",
        "Pausa",
    }},
    {"FET_QG", {
        "Quit",
        "Quitter",
        "Beenden",
        "Esci",
        "Salir",
    }},
    {"FET_RIG", {
        "PRESS NEW INPUT~n~BACK - CANCEL",
        "CHOISISSEZ UNE TOUCHE~n~RETOUR - ANNULER",
        "NEUE EINGABE DR\303\234CKEN~n~ZUR\303\234CK - ABBRUCH",
        "PREMI NUOVO TASTO~n~INDIETRO - ANNULLA",
        "PULSA NUEVO CONTROL~n~ATR\303\201S - CANCELAR",
    }},
    {"FET_RSO", {
        "PREVIOUS SETTING KEPT",
        "R\303\211GLAGE PR\303\211C\303\211DENT GARD\303\211",
        "VORHERIGER WERT BEHALTEN",
        "VALORE PRECEDENTE MANTENUTO",
        "AJUSTE ANTERIOR CONSERVADO",
    }},
    {"FET_STS", {
        "STATS EXPORTED TO STATS.HTML",
        "STATS SAUV\303\211ES DANS STATS.HTML",
        "STATS IN STATS.HTML GESPEICHERT",
        "STATS SALVATE IN STATS.HTML",
        "ESTAD\303\215STICAS GUARDADAS",
    }},
    {"NO_PAK", {
        "Mission pack missing.~n~~n~Check the pack files.~n~~n~Confirm to begin a standard game.",
        "Pack de missions absent.~n~~n~V\303\251rifiez les fichiers.~n~~n~Validez pour une partie standard.",
        "Missionspaket fehlt.~n~~n~Dateien pr\303\274fen.~n~~n~Best\303\244tigen f\303\274r ein Standardspiel.",
        "Pacchetto missioni assente.~n~~n~Controlla i file.~n~~n~Conferma per una partita standard.",
        "Falta el paquete de misiones.~n~~n~Revisa los archivos.~n~~n~Confirma para partida est\303\241ndar.",
    }},
    {"NO_PCCD", {
        "Game data media not found. Cancel to close.",
        "Donn\303\251es de jeu introuvables. Annulez pour fermer.",
        "Spieldaten nicht gefunden. Abbrechen zum Beenden.",
        "Dati di gioco non trovati. Annulla per uscire.",
        "Datos del juego no encontrados. Cancela para salir.",
    }},
    {"REPLAY", {
        "REPLAY",
        "REDIFFUSION",
        "WIEDERHOLUNG",
        "REPLAY",
        "REPETICI\303\223N",
    }},
    {"WIN_95", {
        "Unsupported operating system version.",
        "Syst\303\250me d'exploitation non pris en charge.",
        "Betriebssystem wird nicht unterst\303\274tzt.",
        "Sistema operativo non supportato.",
        "Sistema operativo no compatible.",
    }},
    {"WIN_DX", {
        "Graphics runtime version is too old.",
        "Version du pilote graphique trop ancienne.",
        "Grafik-Laufzeit ist zu alt.",
        "Versione runtime grafico non supportata.",
        "Versi\303\263n de gr\303\241ficos no compatible.",
    }},
    {"WIN_NSC", {
        "No audio output device detected.",
        "Aucun p\303\251riph\303\251rique audio d\303\251tect\303\251.",
        "Kein Audioger\303\244t gefunden.",
        "Nessun dispositivo audio rilevato.",
        "No se detect\303\263 dispositivo de audio.",
    }},
    {"WIN_TTL", {
        "GTA: San Andreas",
        "GTA: San Andreas",
        "GTA: San Andreas",
        "GTA: San Andreas",
        "GTA: San Andreas",
    }},
};

void SetError(std::string *err, const std::string &message)
{
    if (err != nullptr)
        *err = message;
}

char ToUpperAsciiChar(char ch)
{
    if (ch >= 'a' && ch <= 'z')
        return static_cast<char>(ch - ('a' - 'A'));
    return ch;
}

char ToLowerAsciiChar(char ch)
{
    if (ch >= 'A' && ch <= 'Z')
        return static_cast<char>(ch + ('a' - 'A'));
    return ch;
}

std::string ToUpperAscii(const std::string &text)
{
    std::string out = text;
    for (char &ch : out)
        ch = ToUpperAsciiChar(ch);
    return out;
}

std::string ToLowerAscii(const std::string &text)
{
    std::string out = text;
    for (char &ch : out)
        ch = ToLowerAsciiChar(ch);
    return out;
}

uint16_t ReadLe16(const uint8_t *ptr)
{
    return static_cast<uint16_t>(ptr[0]) | (static_cast<uint16_t>(ptr[1]) << 8);
}

uint32_t ReadLe32(const uint8_t *ptr)
{
    return static_cast<uint32_t>(ptr[0]) | (static_cast<uint32_t>(ptr[1]) << 8) |
           (static_cast<uint32_t>(ptr[2]) << 16) | (static_cast<uint32_t>(ptr[3]) << 24);
}

void WriteLe32(std::vector<uint8_t> &out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

bool HasFourcc(const uint8_t *data, size_t size, size_t offset, const char fourcc[4])
{
    if (offset > size || size - offset < 4)
        return false;
    return std::memcmp(data + offset, fourcc, 4) == 0;
}

std::string Hex32(uint32_t value)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned>(value));
    return std::string(buf);
}

const std::array<uint32_t, 256> &Crc32Table()
{
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t crc = i;
            for (int bit = 0; bit < 8; bit++)
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            t[i] = crc;
        }
        return t;
    }();
    return table;
}

const std::array<uint16_t, 256> &GxtToUnicodeTable()
{
    static const std::array<uint16_t, 256> table = []() {
        std::array<uint16_t, 256> t{};
        for (size_t index = 0; index < 128; index++) {
            uint8_t code = kForeignTable[index];
            if (code >= 0x80u)
                t[code] = static_cast<uint16_t>(0x80u + index);
        }
        return t;
    }();
    return table;
}

bool ParseAsciiName8(const uint8_t *raw, std::string *name, std::string *err)
{
    size_t len = 0;
    while (len < 8 && raw[len] != 0) {
        if (raw[len] >= 0x80u) {
            SetError(err, "non-ASCII byte in GXT table name");
            return false;
        }
        len++;
    }
    name->assign(reinterpret_cast<const char *>(raw), len);
    return true;
}

bool IsPs2ButtonToken(const uint8_t *data, size_t len)
{
    if (len != 3 || data[0] != '~' || data[2] != '~')
        return false;
    switch (data[1]) {
        case 'x':
        case 'X':
        case 'o':
        case 'O':
        case 't':
        case 'T':
        case 'q':
        case 'Q':
        case 'u':
        case 'U':
        case 'd':
        case 'D':
        case '<':
        case '>':
        case 'k':
        case 'K':
        case 'm':
        case 'M':
        case 'A':
        case 'j':
        case 'J':
        case 'v':
        case 'V':
        case 'c':
        case 'C':
            return true;
        default:
            return false;
    }
}

char NormalizeButton(uint8_t symbol)
{
    // Uppercase ~A~ marks L3; lowercase ~a~ is a string placeholder.
    if (symbol == 'A')
        return 'A';
    return ToLowerAsciiChar(static_cast<char>(symbol));
}

const char *DefaultButtonAction(char buttonKey)
{
    switch (buttonKey) {
        case 'x':
            return "PED_SPRINT";
        case 'o':
            return "PED_FIREWEAPON";
        case 't':
            return "VEHICLE_ENTER_EXIT";
        case 'q':
            return "PED_JUMPING";
        case 'u':
            return "GO_FORWARD";
        case 'd':
            return "GO_BACK";
        case '<':
            return "CONVERSATION_NO";
        case '>':
            return "CONVERSATION_YES";
        case 'k':
            return "PED_ANSWER_PHONE";
        case 'm':
            return "VEHICLE_LOOKLEFT";
        case 'A':
            return "VEHICLE_HORN";
        case 'j':
            return "PED_LOCK_TARGET";
        case 'v':
            return "VEHICLE_LOOKRIGHT";
        case 'c':
            return "TOGGLE_SUBMISSIONS";
        default:
            return nullptr;
    }
}

const char *LookupButtonOverride(const std::string &tableName, uint32_t keyCrc, char buttonKey)
{
    const ButtonOverride *begin = kEntryButtonOverrides;
    const ButtonOverride *end =
        kEntryButtonOverrides + (sizeof(kEntryButtonOverrides) / sizeof(kEntryButtonOverrides[0]));
    auto cmp = [](const ButtonOverride &entry, const ButtonOverride &target) {
        int tableCmp = std::strcmp(entry.table, target.table);
        if (tableCmp != 0)
            return tableCmp < 0;
        if (entry.keyCrc != target.keyCrc)
            return entry.keyCrc < target.keyCrc;
        return static_cast<unsigned char>(entry.button) < static_cast<unsigned char>(target.button);
    };
    ButtonOverride probe{tableName.c_str(), keyCrc, buttonKey, nullptr};
    const ButtonOverride *it = std::lower_bound(begin, end, probe, cmp);
    if (it != end && std::strcmp(it->table, tableName.c_str()) == 0 && it->keyCrc == keyCrc &&
        it->button == buttonKey) {
        return it->action;
    }
    return nullptr;
}

bool MatchActionFollow(const uint8_t *data, size_t size, size_t start, std::string *action, size_t *endPos)
{
    if (start >= size || data[start] != '~')
        return false;
    size_t pos = start + 1;
    while (pos < size) {
        uint8_t ch = data[pos];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_') {
            pos++;
        } else {
            break;
        }
    }
    if (pos == start + 1 || pos >= size || data[pos] != '~')
        return false;
    action->assign(reinterpret_cast<const char *>(data + start + 1), pos - (start + 1));
    *endPos = pos + 1;
    return true;
}

bool MatchActionFollowAny(const uint8_t *data, size_t size, size_t start, std::string *action,
                          size_t *endPos)
{
    if (start >= size || data[start] != '~')
        return false;
    const uint8_t *closePtr =
        static_cast<const uint8_t *>(std::memchr(data + start + 1, '~', size - (start + 1)));
    if (closePtr == nullptr)
        return false;
    size_t closePos = static_cast<size_t>(closePtr - data);
    if (closePos == start + 1)
        return false;
    action->assign(reinterpret_cast<const char *>(data + start + 1), closePos - (start + 1));
    *endPos = closePos + 1;
    return true;
}

bool IsKPrefixToken(const uint8_t *data, size_t len)
{
    return len == 3 && data[0] == '~' && (data[1] == 'k' || data[1] == 'K') && data[2] == '~';
}

bool IsUnknownActionFollow(uint8_t kChar, const std::string &action)
{
    // Treat lowercase ~k~, underscores, or multi-char tokens after ~K~ as action names.
    return kChar == 'k' || action.size() >= 2u || action.find('_') != std::string::npos;
}

}  // namespace

const std::vector<std::string> &SupportedGxtLanguages()
{
    static const std::vector<std::string> languages = {
        "AMERICAN",
        "FRENCH",
        "GERMAN",
        "ITALIAN",
        "SPANISH",
    };
    return languages;
}

int GxtLanguageIndex(const std::string &language)
{
    std::string upper = ToUpperAscii(language);
    const std::vector<std::string> &languages = SupportedGxtLanguages();
    for (size_t i = 0; i < languages.size(); i++) {
        if (languages[i] == upper)
            return static_cast<int>(i);
    }
    return -1;
}

const std::vector<GxtPortTextEntry> &PortTextEntries()
{
    static const std::vector<GxtPortTextEntry> entries(
        kPortTexts, kPortTexts + (sizeof(kPortTexts) / sizeof(kPortTexts[0])));
    return entries;
}

bool IsValidControllerAction(const std::string &action)
{
    const char *const *begin = kValidControllerActions;
    const char *const *end =
        kValidControllerActions + (sizeof(kValidControllerActions) / sizeof(kValidControllerActions[0]));
    return std::binary_search(begin, end, action.c_str(),
                              [](const char *a, const char *b) { return std::strcmp(a, b) < 0; });
}

uint32_t GxtHash(const std::string &key)
{
    const std::array<uint32_t, 256> &table = Crc32Table();
    // GTA San Andreas omits the final CRC32 complement (JAMCRC).
    uint32_t crc = 0xFFFFFFFFu;
    for (char ch : key) {
        uint8_t byte = static_cast<uint8_t>(ToUpperAsciiChar(ch));
        crc = table[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

bool EncodeGxtText(const std::string &utf8Text, std::vector<uint8_t> *out, std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    out->clear();
    out->reserve(utf8Text.size());

    size_t pos = 0;
    const size_t len = utf8Text.size();
    while (pos < len) {
        uint8_t b0 = static_cast<uint8_t>(utf8Text[pos]);
        uint32_t cp = 0;
        if (b0 < 0x80u) {
            cp = b0;
            pos += 1;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            if (pos + 1 >= len) {
                SetError(err, "truncated two-byte UTF-8 sequence");
                return false;
            }
            uint8_t b1 = static_cast<uint8_t>(utf8Text[pos + 1]);
            if ((b1 & 0xC0u) != 0x80u) {
                SetError(err, "invalid UTF-8 continuation byte");
                return false;
            }
            cp = ((static_cast<uint32_t>(b0 & 0x1Fu)) << 6) | static_cast<uint32_t>(b1 & 0x3Fu);
            if (cp < 0x80u) {
                SetError(err, "overlong UTF-8 sequence");
                return false;
            }
            pos += 2;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (pos + 2 >= len) {
                SetError(err, "truncated three-byte UTF-8 sequence");
                return false;
            }
            uint8_t b1 = static_cast<uint8_t>(utf8Text[pos + 1]);
            uint8_t b2 = static_cast<uint8_t>(utf8Text[pos + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                SetError(err, "invalid UTF-8 continuation byte");
                return false;
            }
            cp = ((static_cast<uint32_t>(b0 & 0x0Fu)) << 12) | ((static_cast<uint32_t>(b1 & 0x3Fu)) << 6) |
                 static_cast<uint32_t>(b2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                SetError(err, "invalid UTF-8 code point");
                return false;
            }
            pos += 3;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (pos + 3 >= len) {
                SetError(err, "truncated four-byte UTF-8 sequence");
                return false;
            }
            uint8_t b1 = static_cast<uint8_t>(utf8Text[pos + 1]);
            uint8_t b2 = static_cast<uint8_t>(utf8Text[pos + 2]);
            uint8_t b3 = static_cast<uint8_t>(utf8Text[pos + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                SetError(err, "invalid UTF-8 continuation byte");
                return false;
            }
            cp = ((static_cast<uint32_t>(b0 & 0x07u)) << 18) | ((static_cast<uint32_t>(b1 & 0x3Fu)) << 12) |
                 ((static_cast<uint32_t>(b2 & 0x3Fu)) << 6) | static_cast<uint32_t>(b3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) {
                SetError(err, "invalid UTF-8 code point");
                return false;
            }
            pos += 4;
        } else {
            SetError(err, "invalid UTF-8 leading byte");
            return false;
        }

        if (cp >= 0x20u && cp <= 0x7Eu) {
            out->push_back(static_cast<uint8_t>(cp));
        } else if (cp >= 0x80u && cp <= 0xFFu && kForeignTable[cp - 0x80u] != 0) {
            out->push_back(kForeignTable[cp - 0x80u]);
        } else {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "character U+%04X has no GXT encoding", static_cast<unsigned>(cp));
            SetError(err, buf);
            return false;
        }
    }
    return true;
}

std::string DecodeGxtText(const uint8_t *data, size_t size)
{
    const std::array<uint16_t, 256> &rev = GxtToUnicodeTable();
    std::string out;
    out.reserve(size);
    for (size_t i = 0; i < size; i++) {
        uint8_t byte = data[i];
        if (byte < 0x80u) {
            out.push_back(static_cast<char>(byte));
        } else if (rev[byte] != 0) {
            uint16_t cp = rev[byte];
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\x%02x", static_cast<unsigned>(byte));
            out.append(buf);
        }
    }
    return out;
}

std::string DecodeGxtText(const std::vector<uint8_t> &data)
{
    return DecodeGxtText(data.empty() ? nullptr : data.data(), data.size());
}

bool ReadGxt(const uint8_t *data, size_t size, GxtArchive *out, std::string *err)
{
    if (data == nullptr || out == nullptr) {
        SetError(err, "null buffer passed to ReadGxt");
        return false;
    }
    out->header.clear();
    out->tables.clear();

    if (size < 8) {
        SetError(err, "GXT data is too short");
        return false;
    }

    size_t pos = 0;
    if (!HasFourcc(data, size, 0, "TABL")) {
        uint16_t version = ReadLe16(data);
        uint16_t bits = ReadLe16(data + 2);
        if (version != kGxtVersion || bits != kGxtBits) {
            SetError(err, "unsupported GXT header version=" + std::to_string(version) +
                              " bits=" + std::to_string(bits));
            return false;
        }
        out->header.assign(data, data + 4);
        pos = 4;
    }

    if (!HasFourcc(data, size, pos, "TABL")) {
        SetError(err, "expected TABL chunk at offset " + std::to_string(pos));
        return false;
    }
    if (size - pos < 8) {
        SetError(err, "TABL header exceeds file length");
        return false;
    }

    uint32_t tablSize = ReadLe32(data + pos + 4);
    if (tablSize % 12 != 0) {
        SetError(err, "TABL size " + std::to_string(tablSize) + " is not a multiple of 12");
        return false;
    }
    size_t tableCount = tablSize / 12;
    size_t tablEntriesStart = pos + 8;
    if (tablSize > size - tablEntriesStart) {
        SetError(err, "TABL chunk exceeds file length");
        return false;
    }
    size_t tablEnd = tablEntriesStart + tablSize;

    std::map<std::string, size_t> tableIndices;
    for (size_t index = 0; index < tableCount; index++) {
        size_t entryPos = tablEntriesStart + 12 * index;
        std::string name;
        if (!ParseAsciiName8(data + entryPos, &name, err))
            return false;
        if (name.empty() || name.size() > kGxtMaxTableName) {
            SetError(err, "invalid GXT table name '" + name + "'");
            return false;
        }
        if (tableIndices.find(name) != tableIndices.end()) {
            SetError(err, "duplicate GXT table '" + name + "'");
            return false;
        }
        uint32_t offset = ReadLe32(data + entryPos + 8);
        size_t cursor = offset;
        if (cursor < tablEnd) {
            SetError(err, "table " + name + " offset overlaps header/TABL");
            return false;
        }

        if (name != "MAIN") {
            if (cursor > size || size - cursor < 8) {
                SetError(err, "table " + name + " header exceeds file length");
                return false;
            }
            std::string checkName;
            if (!ParseAsciiName8(data + cursor, &checkName, err))
                return false;
            if (checkName != name) {
                SetError(err, "table header '" + checkName + "' does not match TABL entry '" + name + "'");
                return false;
            }
            cursor += 8;
        }

        if (!HasFourcc(data, size, cursor, "TKEY") || size - cursor < 8) {
            SetError(err, "expected TKEY chunk for table " + name + " at " + std::to_string(cursor));
            return false;
        }
        uint32_t tkeySize = ReadLe32(data + cursor + 4);
        if (tkeySize % 8 != 0) {
            SetError(err, "table " + name + " TKEY size " + std::to_string(tkeySize) + " is not a multiple of 8");
            return false;
        }
        size_t tkeyStart = cursor + 8;
        if (tkeySize > size - tkeyStart || size - (tkeyStart + tkeySize) < 8) {
            SetError(err, "table " + name + " TKEY exceeds file length");
            return false;
        }
        size_t tkeyEnd = tkeyStart + tkeySize;

        if (!HasFourcc(data, size, tkeyEnd, "TDAT")) {
            SetError(err, "expected TDAT chunk for table " + name + " at " + std::to_string(tkeyEnd));
            return false;
        }
        uint32_t tdatSize = ReadLe32(data + tkeyEnd + 4);
        size_t tdatStart = tkeyEnd + 8;
        if (tdatSize > size - tdatStart) {
            SetError(err, "table " + name + " TDAT exceeds file length");
            return false;
        }
        size_t tdatEnd = tdatStart + tdatSize;

        GxtTable table;
        table.name = name;
        for (size_t kpos = tkeyStart; kpos < tkeyEnd; kpos += 8) {
            uint32_t valueOffset = ReadLe32(data + kpos);
            uint32_t keyCrc = ReadLe32(data + kpos + 4);
            if (valueOffset >= tdatSize) {
                SetError(err, "unterminated string in table " + name + " for key " + Hex32(keyCrc));
                return false;
            }
            size_t absStart = tdatStart + valueOffset;
            const uint8_t *nul =
                static_cast<const uint8_t *>(std::memchr(data + absStart, 0, tdatEnd - absStart));
            if (nul == nullptr) {
                SetError(err, "unterminated string in table " + name + " for key " + Hex32(keyCrc));
                return false;
            }
            if (table.entries.find(keyCrc) != table.entries.end()) {
                SetError(err, "duplicate key " + Hex32(keyCrc) + " in table " + name);
                return false;
            }
            table.entries[keyCrc].assign(data + absStart, nul);
        }

        tableIndices[name] = out->tables.size();
        out->tables.push_back(std::move(table));
    }

    if (tableIndices.find("MAIN") == tableIndices.end()) {
        SetError(err, "GXT archive has no MAIN table");
        return false;
    }
    return true;
}

bool WriteGxt(const GxtArchive &archive, std::vector<uint8_t> *out, std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    out->clear();

    const GxtTable *mainTable = nullptr;
    std::vector<const GxtTable *> ordered;
    ordered.reserve(archive.tables.size());

    std::set<std::string> seenNames;
    for (const GxtTable &table : archive.tables) {
        if (!seenNames.insert(table.name).second) {
            SetError(err, "duplicate GXT table name '" + table.name + "'");
            return false;
        }
        if (table.name == "MAIN")
            mainTable = &table;
    }
    if (mainTable == nullptr) {
        SetError(err, "cannot write GXT without MAIN table");
        return false;
    }
    if (archive.tables.size() > kGxtMaxTables) {
        SetError(err, "GXT table count " + std::to_string(archive.tables.size()) + " exceeds engine limit " +
                          std::to_string(kGxtMaxTables));
        return false;
    }

    // Engine startup reads MAIN immediately after TABL, so MAIN comes first.
    ordered.push_back(mainTable);
    for (const GxtTable &table : archive.tables) {
        if (table.name != "MAIN")
            ordered.push_back(&table);
    }

    for (const GxtTable *table : ordered) {
        if (table->name.empty() || table->name.size() > kGxtMaxTableName) {
            SetError(err, "invalid GXT table name '" + table->name + "'");
            return false;
        }
        for (char ch : table->name) {
            uint8_t byte = static_cast<uint8_t>(ch);
            if (byte == 0 || byte >= 0x80u) {
                SetError(err, "invalid GXT table name '" + table->name + "'");
                return false;
            }
        }
    }

    std::vector<uint8_t> header = archive.header;
    if (header.empty()) {
        header.assign(kDefaultGxtHeader, kDefaultGxtHeader + 4);
    } else if (header.size() != 4) {
        SetError(err, "invalid GXT header size " + std::to_string(header.size()));
        return false;
    }

    size_t tablChunkSize = 8 + 12 * ordered.size();
    size_t baseOffset = header.size() + tablChunkSize;

    std::vector<uint8_t> body;
    std::vector<uint8_t> tablEntries;
    tablEntries.reserve(12 * ordered.size());

    constexpr uint64_t kMaxU32 = 0xFFFFFFFFULL;
    for (const GxtTable *table : ordered) {
        size_t pad = (4u - (body.size() & 3u)) & 3u;
        for (size_t i = 0; i < pad; i++)
            body.push_back(0);

        const uint64_t tableOffset = static_cast<uint64_t>(baseOffset) + static_cast<uint64_t>(body.size());
        if (tableOffset > kMaxU32) {
            SetError(err, "GXT table offset exceeds 32-bit range for table '" + table->name + "'");
            return false;
        }
        uint8_t rawName[8] = {};
        std::memcpy(rawName, table->name.data(), table->name.size());
        tablEntries.insert(tablEntries.end(), rawName, rawName + 8);
        WriteLe32(tablEntries, static_cast<uint32_t>(tableOffset));

        if (table->name != "MAIN")
            body.insert(body.end(), rawName, rawName + 8);

        if (table->entries.size() > kGxtMaxTableEntries) {
            SetError(err, "GXT table '" + table->name + "' entry count exceeds engine limit " +
                              std::to_string(kGxtMaxTableEntries));
            return false;
        }
        std::vector<uint8_t> tkey;
        std::vector<uint8_t> tdat;
        tkey.reserve(table->entries.size() * 8);
        for (const auto &kv : table->entries) {
            uint32_t keyCrc = kv.first;
            const std::vector<uint8_t> &value = kv.second;
            if (!value.empty() && std::memchr(value.data(), 0, value.size()) != nullptr) {
                SetError(err, "embedded NUL byte in " + table->name + ":" + Hex32(keyCrc));
                return false;
            }
            if (static_cast<uint64_t>(tdat.size()) > kMaxU32 ||
                static_cast<uint64_t>(value.size()) >= kMaxU32 - static_cast<uint64_t>(tdat.size())) {
                SetError(err, "GXT TDAT chunk exceeds 32-bit size for table '" + table->name + "'");
                return false;
            }
            WriteLe32(tkey, static_cast<uint32_t>(tdat.size()));
            WriteLe32(tkey, keyCrc);
            tdat.insert(tdat.end(), value.begin(), value.end());
            tdat.push_back(0);
        }

        if (static_cast<uint64_t>(tkey.size()) > kMaxU32 || static_cast<uint64_t>(tdat.size()) > kMaxU32) {
            SetError(err, "GXT chunk size exceeds 32-bit range for table '" + table->name + "'");
            return false;
        }
        const char tkeyTag[4] = {'T', 'K', 'E', 'Y'};
        body.insert(body.end(), tkeyTag, tkeyTag + 4);
        WriteLe32(body, static_cast<uint32_t>(tkey.size()));
        body.insert(body.end(), tkey.begin(), tkey.end());

        const char tdatTag[4] = {'T', 'D', 'A', 'T'};
        body.insert(body.end(), tdatTag, tdatTag + 4);
        WriteLe32(body, static_cast<uint32_t>(tdat.size()));
        body.insert(body.end(), tdat.begin(), tdat.end());
    }

    out->reserve(header.size() + 8 + tablEntries.size() + body.size());
    out->insert(out->end(), header.begin(), header.end());
    const char tablTag[4] = {'T', 'A', 'B', 'L'};
    out->insert(out->end(), tablTag, tablTag + 4);
    WriteLe32(*out, static_cast<uint32_t>(12 * ordered.size()));
    out->insert(out->end(), tablEntries.begin(), tablEntries.end());
    out->insert(out->end(), body.begin(), body.end());
    return true;
}

std::vector<std::string> FindPs2ButtonTokens(const uint8_t *data, size_t size)
{
    std::vector<std::string> found;
    if (data == nullptr || size == 0)
        return found;

    size_t pos = 0;
    while (pos < size) {
        if (data[pos] != '~') {
            pos++;
            continue;
        }
        const uint8_t *closePtr =
            static_cast<const uint8_t *>(std::memchr(data + pos + 1, '~', size - (pos + 1)));
        if (closePtr == nullptr)
            break;
        size_t closePos = static_cast<size_t>(closePtr - data);
        size_t tokLen = closePos - pos + 1;
        size_t matchEnd = closePos + 1;

        if (IsKPrefixToken(data + pos, tokLen)) {
            std::string action;
            size_t followEnd = 0;
            if (MatchActionFollowAny(data, size, matchEnd, &action, &followEnd)) {
                if (IsValidControllerAction(action)) {
                    if (data[pos + 1] == 'k') {
                        pos = followEnd;
                        continue;
                    }
                } else if (IsUnknownActionFollow(data[pos + 1], action)) {
                    found.emplace_back(reinterpret_cast<const char *>(data + pos), followEnd - pos);
                    pos = followEnd;
                    continue;
                }
            }
        }
        if (IsPs2ButtonToken(data + pos, tokLen))
            found.emplace_back(reinterpret_cast<const char *>(data + pos), tokLen);
        pos = matchEnd;
    }
    return found;
}

std::vector<std::string> FindPs2ButtonTokens(const std::vector<uint8_t> &data)
{
    return FindPs2ButtonTokens(data.empty() ? nullptr : data.data(), data.size());
}

std::vector<std::string> FindActionTokens(const uint8_t *data, size_t size)
{
    std::vector<std::string> actions;
    if (data == nullptr || size == 0)
        return actions;

    size_t pos = 0;
    while (pos < size) {
        if (data[pos] != '~') {
            pos++;
            continue;
        }
        const uint8_t *closePtr =
            static_cast<const uint8_t *>(std::memchr(data + pos + 1, '~', size - (pos + 1)));
        if (closePtr == nullptr)
            break;
        size_t closePos = static_cast<size_t>(closePtr - data);
        size_t tokLen = closePos - pos + 1;
        size_t matchEnd = closePos + 1;

        if (IsKPrefixToken(data + pos, tokLen)) {
            std::string action;
            size_t followEnd = 0;
            if (MatchActionFollow(data, size, matchEnd, &action, &followEnd)) {
                actions.push_back(std::move(action));
                pos = followEnd;
                continue;
            }
        }
        pos = matchEnd;
    }
    return actions;
}

std::vector<std::string> FindActionTokens(const std::vector<uint8_t> &data)
{
    return FindActionTokens(data.empty() ? nullptr : data.data(), data.size());
}

std::vector<uint8_t> RemapPs2Tokens(const std::string &tableName,
                                    uint32_t keyCrc,
                                    const uint8_t *data,
                                    size_t size,
                                    std::vector<std::pair<std::string, std::string>> *replacements)
{
    if (replacements != nullptr)
        replacements->clear();
    if (data == nullptr || size == 0)
        return {};
    if (std::memchr(data, '~', size) == nullptr)
        return std::vector<uint8_t>(data, data + size);

    std::vector<uint8_t> out;
    out.reserve(size + 32);
    size_t pos = 0;
    while (pos < size) {
        const uint8_t *tildePtr = static_cast<const uint8_t *>(std::memchr(data + pos, '~', size - pos));
        if (tildePtr == nullptr) {
            out.insert(out.end(), data + pos, data + size);
            break;
        }
        size_t tildePos = static_cast<size_t>(tildePtr - data);
        out.insert(out.end(), data + pos, data + tildePos);

        const uint8_t *closePtr =
            static_cast<const uint8_t *>(std::memchr(data + tildePos + 1, '~', size - (tildePos + 1)));
        if (closePtr == nullptr) {
            out.insert(out.end(), data + tildePos, data + size);
            break;
        }
        size_t closePos = static_cast<size_t>(closePtr - data);
        size_t tokLen = closePos - tildePos + 1;
        size_t matchEnd = closePos + 1;

        if (IsKPrefixToken(data + tildePos, tokLen)) {
            std::string action;
            size_t followEnd = 0;
            if (MatchActionFollowAny(data, size, matchEnd, &action, &followEnd)) {
                if (IsValidControllerAction(action)) {
                    if (data[tildePos + 1] == 'K') {
                        const uint8_t lowerK[3] = {'~', 'k', '~'};
                        out.insert(out.end(), lowerK, lowerK + 3);
                        out.insert(out.end(), data + matchEnd, data + followEnd);
                        if (replacements != nullptr)
                            replacements->emplace_back("~K~", action);
                    } else {
                        out.insert(out.end(), data + tildePos, data + followEnd);
                    }
                    pos = followEnd;
                    continue;
                }
                if (IsUnknownActionFollow(data[tildePos + 1], action)) {
                    out.insert(out.end(), data + tildePos, data + followEnd);
                    pos = followEnd;
                    continue;
                }
            }
        }

        if (IsPs2ButtonToken(data + tildePos, tokLen)) {
            char buttonKey = NormalizeButton(data[tildePos + 1]);
            const char *action = LookupButtonOverride(tableName, keyCrc, buttonKey);
            if (action == nullptr)
                action = DefaultButtonAction(buttonKey);
            const char prefix[4] = {'~', 'k', '~', '~'};
            out.insert(out.end(), prefix, prefix + 4);
            size_t actionLen = std::strlen(action);
            out.insert(out.end(), reinterpret_cast<const uint8_t *>(action),
                       reinterpret_cast<const uint8_t *>(action) + actionLen);
            out.push_back('~');
            if (replacements != nullptr) {
                replacements->emplace_back(
                    std::string(reinterpret_cast<const char *>(data + tildePos), tokLen),
                    std::string(action, actionLen));
            }
            pos = matchEnd;
            continue;
        }

        out.insert(out.end(), data + tildePos, data + matchEnd);
        pos = matchEnd;
    }
    return out;
}

std::vector<uint8_t> RemapPs2Tokens(const std::string &tableName,
                                    uint32_t keyCrc,
                                    const std::vector<uint8_t> &data,
                                    std::vector<std::pair<std::string, std::string>> *replacements)
{
    return RemapPs2Tokens(tableName, keyCrc, data.empty() ? nullptr : data.data(), data.size(), replacements);
}

bool PortTextsForLanguage(const std::string &language,
                          std::map<std::string, std::pair<uint32_t, std::vector<uint8_t>>> *out,
                          std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output map is null");
        return false;
    }
    int langIndex = GxtLanguageIndex(language);
    if (langIndex < 0) {
        SetError(err, "unsupported GXT language '" + language + "'");
        return false;
    }
    out->clear();
    for (const GxtPortTextEntry &entry : PortTextEntries()) {
        std::vector<uint8_t> encoded;
        if (!EncodeGxtText(entry.texts[langIndex], &encoded, err))
            return false;
        std::string keyName(entry.key);
        (*out)[keyName] = std::make_pair(GxtHash(keyName), std::move(encoded));
    }
    return true;
}

bool ConvertGxt(const uint8_t *data,
                size_t size,
                const std::string &language,
                std::vector<uint8_t> *out,
                GxtConvertStats *stats,
                std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    std::map<std::string, std::pair<uint32_t, std::vector<uint8_t>>> portTexts;
    if (!PortTextsForLanguage(language, &portTexts, err))
        return false;

    GxtArchive archive;
    if (!ReadGxt(data, size, &archive, err))
        return false;

    GxtConvertStats localStats;
    localStats.language = ToUpperAscii(language);

    GxtTable *mainTable = nullptr;
    for (GxtTable &table : archive.tables) {
        if (table.name == "MAIN")
            mainTable = &table;
        for (auto &kv : table.entries) {
            uint32_t keyCrc = kv.first;
            std::vector<uint8_t> oldValue = std::move(kv.second);
            std::vector<std::pair<std::string, std::string>> replacements;
            std::vector<uint8_t> newValue =
                RemapPs2Tokens(table.name, keyCrc, oldValue, &replacements);
            if (!replacements.empty()) {
                GxtRemappedEntry item;
                item.table = table.name;
                item.keyCrc = keyCrc;
                localStats.tokenReplacements += replacements.size();
                item.replacements = std::move(replacements);
                item.beforeText = DecodeGxtText(oldValue);
                item.afterText = DecodeGxtText(newValue);
                localStats.remappedEntries.push_back(std::move(item));
            }
            std::vector<std::string> remaining = FindPs2ButtonTokens(newValue);
            if (!remaining.empty()) {
                GxtLeftoverEntry left;
                left.table = table.name;
                left.keyCrc = keyCrc;
                left.tokens = std::move(remaining);
                localStats.leftoverPs2Tokens.push_back(std::move(left));
            }
            kv.second = std::move(newValue);
        }
    }

    if (mainTable == nullptr) {
        SetError(err, "GXT archive has no MAIN table");
        return false;
    }

    for (const auto &kv : portTexts) {
        const std::string &keyName = kv.first;
        uint32_t keyCrc = kv.second.first;
        const std::vector<uint8_t> &encoded = kv.second.second;
        if (mainTable->entries.find(keyCrc) != mainTable->entries.end()) {
            localStats.preservedExistingKeys.push_back(keyName);
        } else {
            mainTable->entries[keyCrc] = encoded;
            localStats.injectedKeys.push_back(keyName);
        }
    }

    if (archive.header.empty())
        archive.header.assign(kDefaultGxtHeader, kDefaultGxtHeader + 4);

    if (!WriteGxt(archive, out, err))
        return false;

    localStats.tables = archive.tables.size();
    localStats.entries = 0;
    for (const GxtTable &table : archive.tables)
        localStats.entries += table.entries.size();
    localStats.remappedCount = localStats.remappedEntries.size();
    localStats.injectedCount = localStats.injectedKeys.size();

    if (stats != nullptr)
        *stats = std::move(localStats);
    return true;
}

std::vector<std::string> DetectDiscLanguages(const std::vector<std::string> &discPaths)
{
    std::set<std::string> upperPaths;
    for (const std::string &path : discPaths)
        upperPaths.insert(ToUpperAscii(path));

    std::vector<std::string> present;
    for (const std::string &language : SupportedGxtLanguages()) {
        if (upperPaths.find("TEXT/" + language + ".GXT") != upperPaths.end())
            present.push_back(language);
    }
    return present;
}

bool ConvertDiscTexts(const std::vector<std::string> &discPaths,
                      const ReadTextFileFn &readDiscFile,
                      const WriteTextFileFn &writeOutputFile,
                      std::vector<GxtConvertStats> *results,
                      std::string *err)
{
    if (!readDiscFile || !writeOutputFile) {
        SetError(err, "missing disc text read or write callback");
        return false;
    }
    std::vector<std::string> languages = DetectDiscLanguages(discPaths);
    if (languages.empty()) {
        SetError(err, "disc image has no recognized TEXT/*.GXT files");
        return false;
    }
    if (results != nullptr)
        results->clear();

    for (const std::string &language : languages) {
        std::vector<uint8_t> raw;
        if (!readDiscFile("TEXT/" + language + ".GXT", &raw, err))
            return false;
        std::vector<uint8_t> converted;
        GxtConvertStats stats;
        if (!ConvertGxt(raw.empty() ? nullptr : raw.data(), raw.size(), language, &converted, &stats, err))
            return false;
        std::string relPath = "text/" + ToLowerAscii(language) + ".gxt";
        if (!writeOutputFile(relPath, converted.empty() ? nullptr : converted.data(), converted.size(), err))
            return false;
        if (results != nullptr)
            results->push_back(std::move(stats));
    }
    return true;
}

std::string FormatGxtReport(const std::string &discLabel, const std::vector<GxtConvertStats> &results)
{
    std::ostringstream oss;
    oss << "Disc: " << discLabel << "\n";
    for (const GxtConvertStats &stats : results) {
        oss << "\n=== " << stats.language << ".GXT ===\n"
            << "Tables: " << stats.tables << ", Entries: " << stats.entries
            << ", Remapped entries: " << stats.remappedCount
            << ", Token replacements: " << stats.tokenReplacements
            << ", Leftover PS2 tokens: " << stats.leftoverPs2Tokens.size()
            << ", Injected keys: " << stats.injectedCount << "\n";
        oss << "Injected keys (" << stats.injectedCount << "): ";
        for (size_t i = 0; i < stats.injectedKeys.size(); i++) {
            if (i > 0)
                oss << ", ";
            oss << stats.injectedKeys[i];
        }
        oss << "\n";
        for (const GxtRemappedEntry &item : stats.remappedEntries) {
            oss << "  " << item.table << ":" << Hex32(item.keyCrc) << " [";
            for (size_t i = 0; i < item.replacements.size(); i++) {
                if (i > 0)
                    oss << ", ";
                oss << item.replacements[i].first << "->" << item.replacements[i].second;
            }
            oss << "] | " << item.afterText << "\n";
        }
    }
    return oss.str();
}

}  // namespace Ps2
