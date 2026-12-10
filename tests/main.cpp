#include "appearance.h"
#include "bedrock_lookup.h"
#include "chunk_cache.h"
#include "head_mask_config.h"
#include "java_worker.h"
#include "messages.h"
#include "packets.h"
#include "wear.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using enderskull::ActorId;
using enderskull::BlockPos;
using enderskull::Facing;
using enderskull::Head;
namespace wire = enderskull::protocol;

void require(bool condition, std::string_view message)
{
    if (!condition) {
        throw std::runtime_error(std::string(message));
    }
}

void testMessages()
{
    namespace msg = enderskull::messages;
    using msg::Language;

    for (const auto locale : {"zh", "zh_CN", "zh_TW", "zh-Hans-CN", "ZH_hant"}) {
        require(msg::fromLocale(locale) == Language::Chinese, "Chinese server locale");
    }
    for (const auto locale : {"en", "en_US", "en-GB", "ja_JP", "", "zhx_CN", "x_zh"}) {
        require(msg::fromLocale(locale) == Language::English, "English fallback for other server locales");
    }

    const auto en = msg::fromLocale("en_US"), zh = msg::fromLocale("zh_CN");
    for (const auto &line : msg::kHelp) {
        require(line.get(en).starts_with("/sk ") && line.get(zh).starts_with("/sk "),
                "localized help uses the primary command");
    }
    for (const auto &line : msg::kAvatarHelp) {
        require(line.get(en).starts_with("/sk avatar ") && line.get(zh).starts_with("/sk avatar "),
                "localized Persona help shows the avatar subcommand");
    }
    require(msg::kNoModel.get(en) != msg::kNoModel.get(zh) &&
                msg::kAvatarPermission.get(en) != msg::kAvatarPermission.get(zh),
            "lookup and permission errors have both languages");

    constexpr std::string_view name = "Player {#42}";
    require(msg::kIssued.get(en, msg::kPlayerHead.get(en, name)) == "Received: Player {#42}'s Head" &&
                msg::kIssued.get(zh, msg::kPlayerHead.get(zh, name)) == "已发放：Player {#42} 的头颅",
            "localize item titles and confirmations without treating names as format strings");
    require(msg::kAvatarShown.get(en, "Persona", msg::kHeadOnly.get(en), msg::kOriginalId.get(en), 60) ==
                    "Persona head-only preview (original ID; 60 seconds). Only you can see it, and nothing "
                    "is saved." &&
                msg::kAvatarShown.get(zh, "Persona", msg::kHeadOnly.get(zh), msg::kOriginalId.get(zh), 60) ==
                    "已发送 Persona 头部预览（原 ID，60 秒）。仅你可见，不写入存档。",
            "localize formatted preview text and its fragments");
}

void testOrientation()
{
    require(enderskull::headFacing(33.0F, 0, 0) == Facing{202.5F, 0, 0}, "floor orientation");
    require(enderskull::headFacing(-220.0F, 0, 0) == Facing{315.0F, 0, 0}, "negative floor yaw");
    require(enderskull::headFacing(0.0F, 0, -1) == Facing{180.0F, 0, -1}, "north wall");
    require(enderskull::headFacing(0.0F, 1, 0) == Facing{270.0F, 1, 0}, "east wall");
    const auto model = enderskull::modelPosition({2, 64, -3}, {180.0F, 0, -1});
    require(std::abs(model.x - 2.5F) < 0.0001F && std::abs(model.y - 64.24F) < 0.0001F &&
                std::abs(model.z + 2.26F) < 0.0001F,
            "wall model position");
    const auto floor = enderskull::modelPosition({0, -59, 3}, {180.0F, 0, 0});
    require(std::abs(floor.y + 59.01F) < 0.0001F, "floor model must not include the eye offset");
    const auto persona_floor = enderskull::personaPosition({0, -59, 3}, {180.0F, 0, 0});
    const auto persona_wall = enderskull::personaPosition({2, 64, -3}, {180.0F, 0, -1});
    require(persona_floor.y > -59 && persona_floor.x == floor.x && persona_floor.z == floor.z &&
                persona_wall.x == model.x && persona_wall.z == model.z && persona_wall.y == model.y,
            "keep the placed actor above the floor, with placement aligned in the client animation");
}

void testTexture()
{
    struct Fixture {
        int width;
        int height;
        std::string_view hash;
    };
    constexpr std::string_view kStandardHash =
        "74685331a3fb1cc27b425a369314e7b4a6fa279403f00444f409f57e0b05a3b5";
    constexpr std::string_view kHdHash = "fa783f69135109137da25cfb2ceb91839f42ac7e3e71fc7749e72288eeb5e4b6";
    for (const auto &[width, height, hash] :
         {Fixture{64, 32, kStandardHash}, Fixture{64, 64, kStandardHash}, Fixture{128, 128, kHdHash}}) {
        const auto uv_bytes = static_cast<std::size_t>(width * width);
        const std::string sample(static_cast<std::size_t>(width * height * 4), '\xff');
        const auto result = enderskull::captureTexture(sample, width, height, 4);
        require(result && enderskull::isClassicSkinKey(result->key) &&
                    enderskull::sha256(result->rgba) == hash,
                "keep the original projected RGBA for compatible rendering");
        require(result->rgba.size() == uv_bytes * 4, "normalized square RGBA");
        require(std::ranges::all_of(std::string_view(result->rgba).substr(uv_bytes),
                                    [](char value) { return value == '\0'; }),
                "fallback projection excludes body pixels");
        require(result->classic && result->classic->rgba.starts_with(sample) &&
                    result->classic->rgba.size() == uv_bytes * 4 && !result->classic->slim,
                "preserve the original full atlas independently of the fallback projection");
    }
    const auto pixel = [](int x, int y) { return static_cast<std::size_t>((y * 64 + x) * 4); };
    std::string legacy(64 * 32 * 4, '\0');
    legacy[pixel(4, 20)] = 'a';
    legacy[pixel(7, 20)] = 'b';
    legacy[pixel(43, 20)] = 'c';
    legacy[pixel(51, 20)] = 'd';
    const auto mirrored = enderskull::captureTexture(legacy, 64, 32, 4, true);
    require(
        mirrored && mirrored->classic && !mirrored->classic->slim &&
            mirrored->classic->rgba[pixel(20, 52)] == 'b' && mirrored->classic->rgba[pixel(23, 52)] == 'a' &&
            mirrored->classic->rgba[pixel(40, 52)] == 'c' && mirrored->classic->rgba[pixel(32, 52)] == 'd',
        "legacy limbs expand with mirrored faces and swapped sides using the original arm shape");

    auto same_head = mirrored->classic->rgba;
    const auto slim = enderskull::captureTexture(same_head, 64, 64, 4, true);
    same_head[pixel(20, 20)] = 'e';
    const auto changed_body = enderskull::captureTexture(same_head, 64, 64, 4);
    require(slim && slim->classic && slim->classic->slim && changed_body && slim->key != mirrored->key &&
                changed_body->key != mirrored->key && changed_body->rgba == mirrored->rgba,
            "different full RGBA and arm variants cannot silently share the projected head key");
    require(!enderskull::captureTexture({}, 32, 32, 4), "accepts unsupported dimensions");
    require(!enderskull::captureTexture({}, 64, 64, 4), "accepts truncated texture");

    const auto uuid = enderskull::randomActorUuid();
    require((uuid[6] & 0xf0U) == 0x40U && (uuid[8] & 0xc0U) == 0x80U, "synthetic UUID variant");
}

void testPackets()
{
    constexpr enderskull::ActorUuid uuid{1,    2,    3,    4,    5,    6,    7,    8,
                                         0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    const std::string uuid_wire("\x08\x07\x06\x05\x04\x03\x02\x01\x88\x77\x66\x55\x44\x33\x22\x11", 16);
    const std::string rgba(64 * 64 * 4, '\0');
    const auto [add, list, unlist] =
        wire::spawn(uuid, 300, {2.5F, 65.6F, -2.5F}, 180.0F, "skin", rgba, "1.26.60.5");
    require(add.id == wire::PacketId::AddPlayer && list.id == wire::PacketId::PlayerList &&
                unlist.id == wire::PacketId::PlayerList,
            "spawn packet order");
    require(add.payload.starts_with(uuid_wire + std::string("\0\xac\x02\0", 4)), "add actor UUID/runtime ID");
    require(add.payload.substr(56, 14) == std::string(9, '\0') + std::string("\x05\x00\x07\x07\x40", 5),
            "air item and invisible metadata encoding");
    require(add.payload.ends_with(std::string("\0\0\0\xff\xff\xff\xff", 7)),
            "2225 optional passenger field between actor links and device ID");
    const std::string entry_prefix = std::string("\x01\x01\x00", 3) + uuid_wire + "\xd8\x04" +
                                     std::string(4, '\0') + std::string(4, '\xff') +
                                     "\x0f"
                                     "enderskull:skin";
    require(list.payload.starts_with(entry_prefix) && list.payload.size() > entry_prefix.size() &&
                list.payload[entry_prefix.size()] != '\0',
            "2225 PlayFab ID is in the PlayerList entry, not the SerializedSkin");
    require(list.payload.ends_with(std::string("\x04"
                                               "true\0\0\0\0\xc0\xc0\xc0\xff",
                                               13)),
            "skin trust and player-list color");
    require(unlist.payload == std::string("\x01\x00\x01", 3) + uuid_wire, "unlist entry");
    require(wire::reveal(300).payload ==
                std::string("\xac\x02\x02\x00\x07\x07\x00\x5b\x07\x07\x00\0\0\0", 14),
            "reveal metadata");
    require(wire::remove(300).payload == "\xd8\x04", "signed unique ID removal");
    require(wire::supports("1.26.60.5") && wire::supports("26.60") && !wire::supports("26.51") &&
                !wire::supports("26.600"),
            "client version gate");
}

void testStore()
{
    enderskull::Store store(":memory:");
    const enderskull::Texture sample{"skin", std::string("r\0ba", 4)};
    store.saveSkin(sample);
    store.saveSkin({"skin", "ignored"});
    require(store.hasSkin("skin") && store.loadSkin("skin") == sample.rgba && !store.hasSkin("missing"),
            "binary skin deduplication");

    constexpr std::string_view dimension = "world:Overworld";
    const Head head{sample.key, {180.0F, 0, 0}};
    store.setHead(dimension, {2, 2, -2}, head);
    store.setHead(dimension, {15, 2, -16}, head);
    store.setHead(dimension, {16, 2, -2}, head);
    store.setHead(dimension, {2, 2, -17}, head);
    store.setHead("world:Nether", {1, 2, -2}, head);

    auto entries = store.loadChunk(dimension, {0, -1});
    std::ranges::sort(entries, {}, &enderskull::ChunkHeads::value_type::first);
    require(entries == enderskull::ChunkHeads{{{2, 2, -2}, head}, {{15, 2, -16}, head}},
            "chunk bounds and dimension isolation");
    require(store.loadChunk(dimension, {1, -1}) == enderskull::ChunkHeads{{{16, 2, -2}, head}},
            "x chunk boundary");
    store.eraseHead(dimension, {2, 2, -2});
    require(store.loadChunk(dimension, {0, -1}) == enderskull::ChunkHeads{{{15, 2, -16}, head}} &&
                store.hasSkin("skin"),
            "erase placement only");
}

void testChunks()
{
    using enderskull::ChunkPos;
    constexpr BlockPos west{-1, 2, -2};
    constexpr BlockPos east{1, 2, -2};
    constexpr BlockPos farther{18, 2, -2};
    constexpr BlockPos out_of_range{25, 2, -2};
    require(enderskull::chunkPosition(west) == ChunkPos{-1, -1} &&
                enderskull::chunkPosition({-17, 2, -16}) == ChunkPos{-2, -1},
            "negative chunk coordinates");

    enderskull::Store store(":memory:");
    const Head head{"skin", {180.0F, 0, 0}};
    store.saveSkin({head.skin_key, "rgba"});
    const std::string dimension = "world:Overworld";
    for (const auto pos : {west, east, farther, out_of_range}) {
        store.setHead(dimension, pos, head);
    }
    enderskull::ChunkCache cache;
    for (const auto pos : {west, east, farther}) {
        cache.load(dimension, enderskull::chunkPosition(pos));
    }
    cache.load("world:Nether", enderskull::chunkPosition(east));

    std::size_t reads = 0;
    bool west_exists = true;
    auto nearby = [&](std::size_t limit, std::string_view dim) {
        return cache.nearby(
            dim, {0.0F, 2.0F, -2.0F}, 24, limit,
            [&](ChunkPos chunk) {
                ++reads;
                return store.loadChunk(dim, chunk);
            },
            [&](BlockPos pos, const Head &) { return pos != west || west_exists; });
    };
    require(nearby(1, dimension) == enderskull::NearbyHeads{{west, head}} && reads == 3,
            "select closest head, with block order breaking ties");
    west_exists = false;
    require(nearby(16, dimension) == enderskull::NearbyHeads{{east, head}, {farther, head}} && reads == 3,
            "repeat refresh reuses rows, excludes stale or out-of-range blocks");
    require(nearby(16, "world:Nether").empty() && reads == 4, "cache dimension isolation");

    store.eraseHead(dimension, east);
    cache.invalidate(dimension, enderskull::chunkPosition(east));
    require(nearby(16, dimension) == enderskull::NearbyHeads{{farther, head}} && reads == 5,
            "write reloads only one chunk");
    cache.unload(dimension, enderskull::chunkPosition(farther));
    require(nearby(16, dimension).empty() && reads == 5, "unloaded chunk no longer renders");
    cache.load(dimension, enderskull::chunkPosition(farther));
    require(nearby(16, dimension) == enderskull::NearbyHeads{{farther, head}} && reads == 6,
            "reload recovers persisted rows");
}

constexpr std::string_view kFixtureHash = "0123456789abcdef0123456789abcdef";

void testJava()
{
    using enderskull::JavaSource;
    using enderskull::makeJavaKey;
    const auto account = makeJavaKey(JavaSource::Player, "Test_Name123");
    require(account && account->value == "test_name123", "case-insensitive Java account key");
    for (auto invalid : {"", "x/y", "with spaces", "abc?x", "éa", "a_123456789012345"}) {
        require(!makeJavaKey(JavaSource::Player, invalid), "invalid Java player input");
    }

    const auto hash = makeJavaKey(JavaSource::Texture, kFixtureHash);
    const auto official = "http://textures.minecraft.net/texture/" + std::string(kFixtureHash);
    require(hash && makeJavaKey(JavaSource::Texture, official) == hash &&
                makeJavaKey(JavaSource::Texture, "0123456789ABCDEF0123456789ABCDEF") == hash,
            "CDN URL and hex normalize to the same key");
    for (auto invalid :
         {"https://example.invalid/texture/", "https://textures.minecraft.net.example.invalid/texture/",
          "https://textures.minecraft.net@127.0.0.1/texture/", "http://textures.minecraft.net:80/texture/",
          "https://textures.minecraft.net/texture/../"}) {
        require(!makeJavaKey(JavaSource::Texture, std::string(invalid) + std::string(kFixtureHash)),
                "texture URL must use the exact CDN path");
    }
    require(!makeJavaKey(JavaSource::Texture, official + "?x=1"), "URL suffix not allowed");
    require(!makeJavaKey(JavaSource::Texture, official + "#fragment"), "URL fragment not allowed");

    const auto profile = [](std::string_view encoded) {
        return R"json({"properties":[{"name":"signature","value":"irrelevant"},{"name":"textures","value":")json" +
               std::string(encoded) + "\"}]}";
    };
    const auto wide_profile = enderskull::javaProfileTexture(
        profile("eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHA6Ly90ZXh0dXJlcy5taW5lY3JhZnQubmV0L3RleHR1"
                "cmUvMDEyMzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYifX19"));
    require(wide_profile && wide_profile->hash == kFixtureHash && !wide_profile->slim,
            "lookup textures by property name and decode Base64");
    const auto slim_profile = enderskull::javaProfileTexture(profile(
        "eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHA6Ly90ZXh0dXJlcy5taW5lY3JhZnQubmV0L3RleHR1"
        "cmUvMDEyMzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYiLCJtZXRhZGF0YSI6eyJtb2RlbCI6InNsaW0ifX19fQ=="));
    require(slim_profile && slim_profile->hash == kFixtureHash && slim_profile->slim,
            "Mojang profile declares the stock slim model");
    require(!enderskull::javaProfileTexture(
                profile("eyJ0ZXh0dXJlcyI6eyJTS0lOIjp7InVybCI6Imh0dHBzOi8vZXhhbXBsZS5pbnZhbGlkL3RleHR1cmUvMDEy"
                        "MzQ1Njc4OUFCQ0RFRjAxMjM0NTY3ODlBQkNERUYifX19")) &&
                !enderskull::javaProfileTexture(profile("eyJ0ZXh0dXJlcyI6e319")) &&
                !enderskull::javaProfileTexture(profile("bad!")) &&
                !enderskull::javaProfileTexture(R"json({"properties":{}})json") &&
                !enderskull::javaProfileTexture("{-"),
            "reject missing, malformed or off-CDN skin property");

    const auto readPng = [](const char *filename) {
        std::ifstream file(std::filesystem::path(ENDERSKULL_FIXTURES) / filename, std::ios::binary);
        require(file.good(), "open generated PNG fixture");
        return std::string(std::istreambuf_iterator<char>{file}, {});
    };
    std::optional<std::string> legacy_projection;
    for (const char *filename : {"java-legacy.png", "java-modern.png"}) {
        auto png = readPng(filename);
        const auto skin = enderskull::decodeJavaSkin(png, true);
        require(skin && skin->classic && skin->rgba.size() == 64 * 64 * 4 &&
                    skin->classic->rgba.size() == skin->rgba.size() &&
                    skin->classic->slim == legacy_projection.has_value(),
                "normalize Java PNG RGBA and use slim only for modern skins");
        require(skin->rgba.substr(0, 4) == "\x12\x34\x56\xff" &&
                    skin->rgba.substr(32 * 4, 4) == "\x51\x79\x82\x80" &&
                    skin->rgba.substr(16 * 64 * 4) == std::string(48 * 64 * 4, '\0'),
                "transparent legacy and modern hat pixels are preserved in the head projection");
        require(!enderskull::decodeJavaSkin(std::string_view(png).substr(0, 33)), "truncated PNG rejected");
        png[19] = 32;
        require(!enderskull::decodeJavaSkin(png), "non-Java dimensions rejected");
        if (legacy_projection) {
            require(skin->rgba == legacy_projection,
                    "equivalent 64x32 and 64x64 heads have the same legacy projection");
        }
        legacy_projection = skin->rgba;
    }

    constexpr auto kHatStart = 32 * 4;
    constexpr auto kArmStart = (16 * 64 + 32) * 4;
    const auto opaque_legacy = enderskull::decodeJavaSkin(readPng("java-legacy-opaque-hat.png"));
    require(opaque_legacy && opaque_legacy->classic &&
                opaque_legacy->classic->rgba.substr(0, 4) == "\x12\x34\x56\xff" &&
                opaque_legacy->classic->rgba.substr(kHatStart, 4) == std::string_view("\x51\x79\x82\0", 4) &&
                opaque_legacy->classic->rgba.substr(kArmStart, 4) == "\x0e\x16\x4b\xcf" &&
                opaque_legacy->rgba.substr(kHatStart, 4) == std::string_view("\x51\x79\x82\0", 4),
            "fully opaque legacy right half clears only hat alpha, including alpha 128");
}

void testBedrockLookup()
{
    using namespace enderskull;
    const auto key = bedrockGamertag("玩家 Name#42");
    require(key == "玩家 name#42" && encodeGamertag(*key) == "%E7%8E%A9%E5%AE%B6%20name%2342",
            "keep the complete tag and escape UTF-8 as one URL segment");
    for (auto invalid : {"", " ", " Xbox", "Xbox ", "/path", "x%20y", "a\nb", "x#", "#42", "abc#wrong",
                         "a#42#1", "x\xC0\xAF", "§4red"}) {
        require(!bedrockGamertag(invalid), "reject invalid gamertag");
    }
    constexpr std::string_view exact = "9007199254740993";
    require(std::get<std::string>(readXuid(200, R"({"xuid":9007199254740993})")) == exact,
            "do not round XUIDs through floating point");
    require(std::get<std::string>(readXuid(200, R"({"xuid":"18446744073709551615"})")) ==
                "18446744073709551615",
            "accept a decimal string without overflowing");
    require(std::get<BedrockError>(readXuid(200, "{}")) == BedrockError::UnknownGamertag &&
                std::get<BedrockError>(readXuid(404, "")) == BedrockError::UnknownGamertag &&
                std::get<BedrockError>(readXuid(400, "")) == BedrockError::InvalidGamertag &&
                std::get<BedrockError>(readXuid(503, "")) == BedrockError::ResolverUnavailable,
            "distinguish unknown tags, invalid tags and transient errors");
    for (const auto invalid : {R"({"xuid":0})", R"({"xuid":-1})", R"({"xuid":1.2})",
                               R"({"xuid":"1/ModelBinary"})", R"({"xuid":"18446744073709551616"})", "[]"}) {
        require(std::get<BedrockError>(readXuid(200, invalid)) == BedrockError::ResolverUnavailable,
                "invalid IDs do not become model requests");
    }
}

using Json = nlohmann::json;

std::string fixtureGlb(const std::function<void(Json &)> &change = {})
{
    // Generated 2x2 RGBA PNG: red, green, blue, transparent yellow.
    constexpr std::string_view png("\x89\x50\x4e\x47\x0d\x0a\x1a\x0a\x00\x00\x00\x0d\x49\x48\x44\x52"
                                   "\x00\x00\x00\x02\x00\x00\x00\x02\x08\x06\x00\x00\x00\x72\xb6\x0d"
                                   "\x24\x00\x00\x00\x17\x49\x44\x41\x54\x78\x9c\x63\xf8\xcf\xc0\xf0"
                                   "\x1f\x0c\x19\x18\xfe\xff\xff\xff\x9f\x81\x01\x00\x46\xcb\x07\xf9"
                                   "\x01\x7a\xa8\xf9\x00\x00\x00\x00\x49\x45\x4e\x44\xae\x42\x60\x82",
                                   80);
    const auto put32 = [](std::string &s, std::uint32_t value) {
        for (unsigned shift = 0; shift < 32; shift += 8) {
            s.push_back(std::bit_cast<char>(static_cast<std::uint8_t>(value >> shift)));
        }
    };
    std::string bin;
    for (float v : {-4.F, 0.F, 4.F, 4.F, 0.F, 4.F, 4.F, 8.F, 4.F, -4.F,
                    8.F,  4.F, 0.F, 1.F, 1.F, 1.F, 1.F, 0.F, 0.F, 0.F}) {
        put32(bin, std::bit_cast<std::uint32_t>(v));
    }
    bin.append("\0\x01\x02\0\x02\x03\0\0", 8);  // u8 indices, padded to the next bufferView.
    bin.append(png);

    auto doc = Json::parse(R"({
        "asset":{"version":"2.0"},
        "scene":0,
        "scenes":[{"nodes":[0]}],
        "nodes":[
            {"name":"body","translation":[0,24,0],"mesh":404,"children":[1,3]},
            {"name":"head","mesh":0,"children":[2]},
            {"name":"cape","mesh":404},
            {"name":"hat","translation":[1,1,0.75],"mesh":1}
        ],
        "meshes":[
            {"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"material":0}]},
            {"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"indices":2,"material":1}]}
        ],
        "accessors":[
            {"bufferView":0,"componentType":5126,"type":"VEC3","count":4},
            {"bufferView":1,"componentType":5126,"type":"VEC2","count":4},
            {"bufferView":2,"componentType":5121,"type":"SCALAR","count":6}
        ],
        "buffers":[{"byteLength":168}],
        "bufferViews":[
            {"buffer":0,"byteOffset":0,"byteLength":48},
            {"buffer":0,"byteOffset":48,"byteLength":32},
            {"buffer":0,"byteOffset":80,"byteLength":6},
            {"buffer":0,"byteOffset":88,"byteLength":80}
        ],
        "images":[{"bufferView":3,"mimeType":"image/png"}],
        "textures":[{"source":0}],
        "materials":[
            {"alphaMode":"MASK","doubleSided":true,"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}},
            {"alphaMode":"MASK","pbrMetallicRoughness":{"baseColorTexture":{"index":0},"baseColorFactor":[0.25,1,1,1]}}
        ]
    })");
    if (change) {
        change(doc);
    }
    auto json = doc.dump();
    json.append((4 - json.size() % 4) % 4, ' ');
    std::string glb("glTF");
    put32(glb, 2);
    put32(glb, static_cast<std::uint32_t>(28 + json.size() + bin.size()));
    put32(glb, static_cast<std::uint32_t>(json.size()));
    glb.append("JSON").append(json);
    put32(glb, static_cast<std::uint32_t>(bin.size()));
    glb.append("BIN\0", 4).append(bin);
    return glb;
}

const Json &placedCubes(const Json &geometry)
{
    return geometry.at("minecraft:geometry").at(0).at("bones").at(0).at("cubes");
}

void testBedrockModel()
{
    using namespace enderskull;
    auto glb = fixtureGlb();
    const auto model = decodeBedrockGlb(glb);
    require(model && model->rgba.size() == kModelRgbaSize, "convert embedded PNG and indexed quads");
    const auto geometry = Json::parse(model->geometry);
    const auto &cubes = placedCubes(geometry);
    require(cubes.size() == 2 && cubes[0]["origin"] == Json::array({-4, 0, -4}) &&
                cubes[1]["origin"] == Json::array({-3, 1, -4.75}),
            "head and displaced accessory stay 3D; body and cape are excluded");
    require(cubes[0]["uv"]["north"]["uv"] == Json::array({1, 1}) &&
                cubes[0]["uv"]["north"]["uv_size"] == Json::array({2, 2}) &&
                cubes[0]["uv"]["south"]["uv_size"] == Json::array({-2, 2}) &&
                cubes[1]["uv"]["north"]["uv"] == Json::array({5, 1}) && !cubes[1]["uv"].contains("south"),
            "keep front orientation, double sidedness, and independent material UVs");
    const auto pixel = [&](int x, int y) {
        return std::string_view(model->rgba)
            .substr(static_cast<std::size_t>(4 * (y * kModelAtlasSize + x)), 4);
    };
    require(pixel(1, 1) == std::string_view("\xff\0\0\xff", 4) &&
                pixel(2, 1) == std::string_view("\0\xff\0\xff", 4) &&
                pixel(1, 2) == std::string_view("\0\0\xff\xff", 4) &&
                pixel(2, 2) == std::string_view("\xff\xff\0\0", 4) &&
                pixel(5, 1) == std::string_view("\x89\0\0\xff", 4),
            "bake original texels, transparent mask, and linear material tint");
    require(!decodeBedrockGlb(std::string_view(glb).substr(0, glb.size() - 1)), "reject truncated GLB");
    glb[glb.size() - 88] = '\x7f';
    require(!decodeBedrockGlb(glb), "reject out-of-range index");
    require(
        !decodeBedrockGlb(fixtureGlb([](Json &j) { j["images"][0]["uri"] = "https://example.invalid/"; })) &&
            !decodeBedrockGlb(fixtureGlb([](Json &j) { j["accessors"][0]["count"] = 1000; })) &&
            !decodeBedrockGlb(fixtureGlb([](Json &j) { j["nodes"][1]["children"] = Json::array({0}); })) &&
            !decodeBedrockGlb(
                fixtureGlb([](Json &j) { j["nodes"][3]["rotation"] = Json::array({0.5, 0.5, 0.5, 0.5}); })),
        "reject external images, oversized accessors, cyclic nodes and unsupported rotations");
}

void testBedrockGlbFile(const char *path)
{
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "open local GLB sample");
    std::string glb(enderskull::kMaxBedrockGlb + 1, '\0');
    file.read(glb.data(), static_cast<std::streamsize>(glb.size()));
    glb.resize(static_cast<std::size_t>(file.gcount()));
    const auto model = enderskull::decodeBedrockGlb(glb);
    require(model.has_value(), "GLB sample not supported");
    std::cout << "GLB head: " << placedCubes(Json::parse(model->geometry)).size()
              << " surfaces, 128x128 RGBA atlas\n";
}

using namespace std::chrono_literals;

template <typename Ready> void waitFor(Ready ready)
{
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!ready()) {
        require(std::chrono::steady_clock::now() < deadline, "timed out waiting for Java worker fixture");
        std::this_thread::sleep_for(2ms);
    }
}

void testJavaQueue()
{
    using namespace enderskull;
    std::atomic<bool> release = false;
    std::atomic<int> loads = 0;
    const auto first = *makeJavaKey(JavaSource::Player, "Notch");
    JavaWorker worker([&](const JavaKey &key, std::stop_token stop) -> JavaResult {
        ++loads;
        while (!release && !stop.stop_requested()) {
            std::this_thread::sleep_for(2ms);
        }
        return key == first ? JavaResult{JavaSkin{"Notch", {"skin", "rgba"}}} : JavaError::NoSkin;
    });
    require(worker.submit(first), "submit Java request");
    for (int index = 0; index < 7; ++index) {
        require(worker.submit(*makeJavaKey(JavaSource::Player, "fixture" + std::to_string(index))),
                "submit queued request");
    }
    require(worker.submit(*makeJavaKey(JavaSource::Player, "NOTCH")), "dedup before capacity check");
    require(!worker.submit(*makeJavaKey(JavaSource::Player, "overflow")), "bounded pending queue");
    release = true;
    std::vector<JavaCompletion> results;
    waitFor([&] {
        for (auto &entry : worker.takeCompleted()) {
            results.push_back(std::move(entry));
        }
        return results.size() == 8;
    });
    require(loads == 8 && std::get<JavaSkin>(results.front().result).player_name == "Notch",
            "identical queued requests resolved once");
    require(worker.submit(first), "repeat Java request");
    results.clear();
    waitFor([&] {
        results = worker.takeCompleted();
        return !results.empty();
    });
    require(std::holds_alternative<JavaSkin>(results.front().result) && loads == 8, "repeat hits cache");

    std::atomic<bool> started = false;
    std::atomic<bool> stopped = false;
    {
        JavaWorker shutting_down([&](const JavaKey &, std::stop_token stop) -> JavaResult {
            started = true;
            while (!stop.stop_requested()) {
                std::this_thread::sleep_for(2ms);
            }
            stopped = true;
            return JavaError::Unavailable;
        });
        require(shutting_down.submit(first), "submit request before shutdown");
        waitFor([&] { return started.load(); });
    }
    require(stopped, "shutdown stops and joins worker");
}

constexpr enderskull::ActorUuid kAvatarSource{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                              0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18};
constexpr std::string_view kAvatarSourceWire("\x08\x07\x06\x05\x04\x03\x02\x01"
                                             "\x18\x17\x16\x15\x14\x13\x12\x11",
                                             16);
constexpr std::string_view kPreviewIdentity("\0\0\x05"
                                            "false\0",
                                            9);

std::string wireField(std::string_view value)
{
    require(value.size() < 128, "fixture field must fit a one-byte length");
    return static_cast<char>(value.size()) + std::string(value);
}

std::string fixtureAppearance()
{
    const std::string image("\x01\0\0\0\x01\0\0\0\x04\x01\x02\x03\xff", 13);
    std::string visual =
        wireField("persona-asset") + wireField(R"({"geometry":{"default":"geometry.fixture"}})") + image;
    visual += '\x01';  // One image animation
    visual += image;
    visual.append("\x01\0\0\x80\x3f\x01", 6);  // Type, one frame, expression
    visual += std::string(9, '\0');            // Empty cape image
    visual += wireField(R"({"geometry.fixture":{}})") + wireField("1.26.60") +
              wireField(R"({"face_animation":true})") + wireField("cape-asset") + wireField("full-asset");
    visual.append("\x01\x11\x22\x33\xff\x01", 6);  // Arm width, skin color, one Persona piece
    visual += wireField("hair-asset");
    visual.append("\x0e\0\0\0", 4);    // Hair piece type
    visual.append(kAvatarSourceWire);  // Cosmetic pack ID
    visual += '\x01';                  // Default piece
    visual += wireField("hair-product");
    visual += '\x01';  // One tint entry
    visual += wireField("hair");
    visual.append("\x61\x62\x63\xff\x11\x22\x33\xff\x21\x22\x23\xff\x41\x42\x43\xff", 16);
    visual.append("\x01\x01\0", 3);  // Premium, Persona, Cape on Classic
    return visual;
}

std::string fixturePlayerSkin()
{
    return std::string(kAvatarSourceWire) + fixtureAppearance() + "\x01\x01" + wireField("true") +
           wireField("source-profile-hash") + wireField("new") + wireField("old");
}

std::string fixturePlayerList()
{
    // A Remove with a different UUID precedes the genuine source's Add.
    std::string list("\x02\0\x01", 3);
    list.append(16, '\x55');
    list.append("\x01\0", 2);
    list.append(kAvatarSourceWire);
    list += '\x0e';  // Signed actor ID 7
    list += wireField("source-name") + wireField("source-xuid") + wireField("source-playfab") +
            wireField("source-platform");
    list.append("\x08\0\0\0", 4);
    list += fixtureAppearance() + "\x01\x01" + wireField("true") + wireField("source-profile-hash");
    list.append(7, '\0');
    return list;
}

std::string fixtureVisual(const enderskull::AppearanceView &view)
{
    return wireField(view.skin_id) + std::string(view.before_full_id) + wireField(view.full_id) +
           std::string(view.after_full_id);
}

void testClassicArmHints()
{
    using namespace enderskull;
    ClassicArmHints hints;
    AvatarCapture capture;
    const auto observe = [&](wire::PacketId id, std::string_view payload) {
        observeAppearancePacket(id, payload, hints, capture);
    };
    auto pixels = std::string(64 * 64 * 4, '\x55');
    const auto skin = [&](bool slim, bool renamed) {
        const auto key = std::string(64, 'a');
        auto bytes = *wire::serializeClassicSkin(key, pixels, "1.26.60", slim);
        if (renamed) {
            // Real packet has no EnderSkull cache ID. Keep its texture and arm fields unchanged.
            const auto synthetic_id = wireField("enderskull:classic:v3:" + key);
            for (int i = 0; i < 2; ++i) {
                bytes.replace(bytes.find(synthetic_id), synthetic_id.size(), wireField("native-skin"));
            }
        }
        return bytes;
    };
    const auto list = [&](bool slim, ActorId actor) {
        return wire::spawnWornPersona(kAvatarSource, actor, {{0, 64, 0}, 0, 0}, skin(slim, true))[0];
    };
    const auto update = [&](bool slim, bool renamed) {
        return std::string(kAvatarSourceWire) + skin(slim, renamed) + wireField("new") + wireField("old");
    };
    const auto match = [&] { return hints.slim(kAvatarSource, pixels, 64, 64); };
    const auto natural = list(true, 7);
    observe(natural.id, natural.payload);
    require(match() == true && !hints.slim({}, pixels, 64, 64) &&
                !hints.slim(kAvatarSource, pixels, 128, 128),
            "arm hints require matching UUID and image dimensions");
    auto mismatched = pixels;
    mismatched.back() ^= '\x01';
    require(!hints.slim(kAvatarSource, mismatched, 64, 64), "arm hints require all original RGBA bytes");

    const auto synthetic = list(false, ActorId{1} << 61);
    observe(synthetic.id, synthetic.payload);
    observe(wire::PacketId::PlayerSkin, update(false, false));
    require(match() == true, "synthetic runtime and reserved skin IDs never replace natural hints");

    const auto wide = update(false, true);
    observe(wire::PacketId::PlayerSkin, std::string_view(wide).substr(0, wide.size() - 1));
    require(match() == true, "malformed skin updates leave existing hints alone");
    observe(wire::PacketId::PlayerSkin, wide);
    require(match() == false, "PlayerSkin changes the arm hint without requiring a new join");

    observe(wire::PacketId::PlayerSkin, fixturePlayerSkin());
    require(!match(), "a newer Persona appearance removes the old arm hint");
    observe(natural.id, natural.payload);
    hints.erase(kAvatarSource);
    require(!match(), "disconnect forgets the source");
    observe(natural.id, natural.payload);
    hints.clear();
    require(!match(), "shutdown forgets all hints");

    const ActorUuid viewer{0xc3};
    require(capture.arm(viewer, kAvatarSource), "prepare simultaneous capture and arm-hint observation");
    observe(natural.id, natural.payload + '\0');
    require(!match() && !capture.take(viewer), "malformed list publishes neither a hint nor an avatar");
    observe(natural.id, natural.payload);
    const auto snapshot = capture.take(viewer);
    require(match() == true && snapshot && !snapshot->persona && snapshot->skin_id == "native-skin",
            "one validated packet feeds an armed capture and its arm hint");
}

void testAvatarWire()
{
    using enderskull::readAppearances;
    const std::array fixtures{
        wire::Packet{wire::PacketId::PlayerList, fixturePlayerList()},
        wire::Packet{wire::PacketId::PlayerSkin, fixturePlayerSkin()},
    };
    for (const auto &[id, payload] : fixtures) {
        const auto entries = readAppearances(id, payload);
        require(entries && entries->size() == 1, "avatar packet framing and list variants");
        const auto &source = entries->front();
        require(source.source == kAvatarSource && source.persona &&
                    fixtureVisual(source) == fixtureAppearance(),
                "capture canonical UUID and all original appearance fields byte-for-byte");

        const auto snapshot = enderskull::previewAppearance(source);
        require(snapshot.persona && snapshot.skin_id == "persona-asset" && snapshot.full_id == "full-asset" &&
                    snapshot.after_full_id.find("source-profile-hash") == std::string::npos,
                "capture render fields and keep the original IDs separately");

        const auto new_uuid = enderskull::randomActorUuid();
        const auto [list, add] = wire::spawnAvatar(new_uuid, 777, {4.0F, 65, 6.0F}, 180.0F, snapshot);
        require(list.id == wire::PacketId::PlayerList && add.id == wire::PacketId::AddPlayer,
                "preview preloads a list entry before spawning the hidden actor");
        require(list.payload.find("source-xuid") == std::string::npos &&
                    list.payload.find("source-playfab") == std::string::npos &&
                    list.payload.find("geometry.enderskull.head") == std::string::npos &&
                    list.payload.find("source-profile-hash") == std::string::npos,
                "do not copy the real player identity or substitute skull geometry");
        const auto preview = readAppearances(list.id, list.payload);
        require(preview && preview->size() == 1 && preview->front().source == new_uuid &&
                    list.payload.find(kPreviewIdentity) != std::string::npos,
                "new visual actor with its own UUID and unverified preview policy");
        const auto &visible = preview->front();
        require(visible.skin_id.starts_with("persona-enderskull:avatar:") &&
                    visible.skin_id != source.skin_id && visible.full_id == visible.skin_id &&
                    visible.persona == source.persona && visible.before_full_id == source.before_full_id &&
                    visible.after_full_id == source.after_full_id,
                "only the paired cache IDs change; geometry, RGBA, animations and Persona tints are intact");
        const auto control_packets = wire::spawnAvatar(new_uuid, 777, {4.0F, 65, 6.0F}, 180.0F, snapshot,
                                                       enderskull::AvatarSkinIds::Original);
        const auto control = readAppearances(control_packets[0].id, control_packets[0].payload);
        require(control && control->size() == 1 && fixtureVisual(control->front()) == fixtureAppearance() &&
                    control_packets[0].payload.find(kPreviewIdentity) != std::string::npos,
                "original-ID control uses the same appearance without promoting trust");

        auto renamed_source = snapshot;
        renamed_source.skin_id = "another-source-id";
        renamed_source.full_id = "another-source-full-id";
        const auto keyFor = [&](const enderskull::AvatarAppearance &appearance) {
            const auto packets = wire::spawnAvatar(kAvatarSource, 12345, {0, 64, 0}, 0, appearance);
            const auto entries = readAppearances(packets[0].id, packets[0].payload);
            require(entries && entries->size() == 1, "renamed source decodes");
            return std::string(entries->front().skin_id);
        };
        require(keyFor(renamed_source) == visible.skin_id, "same appearance shares an ID across actors");
        const auto tint = renamed_source.after_full_id.find(std::string_view("\x61\x62\x63\xff", 4));
        require(tint != std::string::npos, "fixture tint present");
        renamed_source.after_full_id[tint] = '\x30';
        require(keyFor(renamed_source) != visible.skin_id, "Persona tint changes the paired IDs");
        const auto [remove, unlist] = wire::despawnAvatar(new_uuid, 777);
        const auto empty = readAppearances(unlist.id, unlist.payload);
        require(remove.id == wire::PacketId::RemoveActor && empty && empty->empty() &&
                    unlist.payload.starts_with(std::string("\x01\0\x01", 3)),
                "remove the actor before unlisting its skin");

        for (std::size_t i = 0; i < payload.size(); ++i) {
            require(!readAppearances(id, std::string_view(payload).substr(0, i)),
                    "reject truncated packets without a partial capture");
        }
        require(!readAppearances(id, payload + '\0'), "reject trailing bytes");
    }
    const auto legacy =
        wire::spawn(kAvatarSource, 300, {0, 64, 0}, 0, "test", std::string(64 * 64 * 4, '\0'), "1.26.60.5");
    const auto classic = readAppearances(legacy[1].id, legacy[1].payload);
    require(classic && classic->size() == 1 && !classic->front().persona,
            "classic skin and multi-byte blob size");
    require(!readAppearances(wire::PacketId::PlayerList, std::string("\x01\x01\x01", 3)),
            "reject action/variant disagreement");
    require(!readAppearances(wire::PacketId::PlayerList, std::string("\xff\xff\xff\xff\x10", 5)),
            "reject overflowing packet count");
    require(!readAppearances(wire::PacketId::AddPlayer, fixtures.front().payload),
            "do not consume unrelated packets");
    testClassicArmHints();
}

void testAvatarCapture()
{
    using namespace enderskull;
    AvatarCapture capture;
    ClassicArmHints hints;
    const auto observe = [&](std::string_view payload) {
        observeAppearancePacket(wire::PacketId::PlayerSkin, payload, hints, capture);
    };
    ActorUuid viewer{0xa1};
    ActorUuid other_viewer{0xa2};
    ActorUuid other_source{0xb1};
    const auto packet = fixturePlayerSkin();

    observe(packet);
    require(!capture.take(viewer), "unarmed packets produce no snapshot");
    require(capture.arm(viewer, other_source), "arm preview for a selected source");
    observe(packet);
    require(!capture.take(viewer), "ignore updates for other sources");
    require(capture.arm(viewer, kAvatarSource) && capture.arm(other_viewer, kAvatarSource),
            "replace request and share the source with another observer");
    observe(std::string_view(packet).substr(0, packet.size() - 1));
    require(!capture.take(viewer), "do not publish a partial result");
    {
        const std::jthread receive([&] { observe(packet); });
    }
    const auto result = capture.take(viewer);
    require(result && result->persona && result == capture.take(other_viewer) && !capture.take(viewer),
            "arrival on another thread hands off one owned snapshot to matching observers");

    require(capture.arm(viewer, kAvatarSource), "arm another request");
    observe(packet);
    capture.cancel(viewer);
    require(!capture.take(viewer), "cancel also discards completed snapshots");
    for (unsigned index = 1; index <= 8; ++index) {
        require(capture.arm(ActorUuid{static_cast<std::uint8_t>(index)}, kAvatarSource),
                "bounded queue slot");
    }
    require(!capture.arm(viewer, kAvatarSource) && capture.arm(ActorUuid{1}, other_source),
            "full queue rejects new viewers but allows replacement");
    capture.clear();
    require(capture.arm(viewer, kAvatarSource), "clearing releases pending capacity");
}

std::string markVariantBytes(std::int32_t mark)
{
    std::string marker("\x2b\x02\x02", 3);  // MarkVariant (43), Int variant, Int type.
    auto encoded = static_cast<std::uint32_t>(mark) * 2;
    while (encoded >= 128) {
        marker += static_cast<char>((encoded & 0x7fU) | 0x80U);
        encoded >>= 7;
    }
    marker += static_cast<char>(encoded);
    return marker;
}

void testHeadMask()
{
    const auto stack = [](bool required, std::string_view id, std::string_view version,
                          std::string_view subpack = {}) {
        std::string payload{static_cast<char>(required), '\x02'};
        payload += wireField("11111111-1111-1111-1111-111111111111") + wireField("1.0.0") + wireField("");
        payload += wireField(id) + wireField(version) + wireField(subpack);
        payload += wireField("1.26.60");
        payload.append("\x01\0\0\0", 4);
        payload += wireField("test_experiment");
        payload.append("\x01\x01\0", 3);
        return payload;
    };
    const auto expected = stack(true, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion);
    require(wire::requiresHeadMaskPack(expected), "recognize the exact mandatory mask in the stack");
    require(!wire::requiresHeadMaskPack(stack(false, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion)),
            "the pack must be mandatory");
    require(!wire::requiresHeadMaskPack(stack(true, "not-the-mask", wire::kHeadMaskPackVersion)),
            "different pack");
    require(!wire::requiresHeadMaskPack(stack(true, wire::kHeadMaskPackId, "0.0.1")), "different version");
    require(!wire::requiresHeadMaskPack(stack(true, wire::kHeadMaskPackId, wire::kHeadMaskPackVersion, "x")),
            "unexpected subpack");
    for (std::size_t size = 0; size < expected.size(); ++size) {
        require(!wire::requiresHeadMaskPack(std::string_view(expected).substr(0, size)), "truncated stack");
    }
    require(!wire::requiresHeadMaskPack(expected + 'x'), "unexpected trailing stack data");

    const auto source_skin = fixturePlayerSkin();
    const auto views = enderskull::readAppearances(wire::PacketId::PlayerSkin, source_skin);
    require(views && views->size() == 1, "parse Persona fixture");
    const auto appearance = enderskull::previewAppearance(views->front());
    for (const auto ids : {enderskull::AvatarSkinIds::Preview, enderskull::AvatarSkinIds::Original}) {
        const auto full = wire::spawnAvatar(kAvatarSource, 777, {4.0F, 65, 6.0F}, 180, appearance, ids);
        const auto mask = wire::spawnAvatar(kAvatarSource, 777, {4.0F, 65, 6.0F}, 180, appearance, ids,
                                            enderskull::AvatarForm::Head);
        require(full[0].payload == mask[0].payload, "both modes must preserve the entire skin payload");
        const auto marker = markVariantBytes(wire::kHeadMaskMark);
        auto normalized = mask[1].payload;
        constexpr std::size_t kMetadata = 65;
        constexpr std::size_t kAfterScale = 81;
        require(full[1].payload.at(kMetadata) == '\x05' && normalized.at(kMetadata) == '\x06' &&
                    normalized.compare(kAfterScale, marker.size(), marker) == 0,
                "only the head actor gets the metadata marker");
        normalized.erase(kAfterScale, marker.size());
        normalized[kMetadata] = '\x05';
        require(normalized == full[1].payload, "hide body without changing position, flags, or scale");
    }
}

void testPlacedPersona()
{
    using namespace enderskull;
    struct DatabaseFile {
        std::filesystem::path path;
        ~DatabaseFile()
        {
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
        }
    };
    const auto uuid = randomActorUuid();
    const auto nonce = sha256({reinterpret_cast<const char *>(uuid.data()), uuid.size()});
    const DatabaseFile file{std::filesystem::temp_directory_path() / ("enderskull-" + nonce + ".sqlite3")};
    {
        // An actual pre-Persona database, with a classic skin and an existing placement.
        constexpr auto sql = R"sql(
            CREATE TABLE skins (id TEXT PRIMARY KEY, rgba BLOB NOT NULL);
            CREATE TABLE heads (dim TEXT, x INTEGER, y INTEGER, z INTEGER, skin TEXT NOT NULL
                REFERENCES skins(id), yaw REAL NOT NULL, dx INTEGER NOT NULL, dz INTEGER NOT NULL,
                PRIMARY KEY (dim,x,z,y));
            INSERT INTO skins VALUES ('legacy',zeroblob(16384));
            INSERT INTO heads VALUES ('lab:Overworld',6,64,3,'legacy',180,0,0);
        )sql";
        sqlite3 *db = nullptr;
        const auto path = file.path.u8string();
        const auto opened = sqlite3_open(reinterpret_cast<const char *>(path.c_str()), &db);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard(db, sqlite3_close);
        require(opened == SQLITE_OK && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK,
                "create the legacy schema before Store opens");
    }

    const auto source_packet = fixturePlayerSkin();
    const auto source = readAppearances(wire::PacketId::PlayerSkin, source_packet);
    require(source && source->size() == 1, "read Persona fixture");
    auto snapshot = previewAppearance(source->front());
    constexpr BlockPos floor{2, 64, 3};
    constexpr BlockPos wall{3, 65, 3};
    constexpr BlockPos legacy{6, 64, 3};
    constexpr Facing floor_facing{22.5F, 0, 0};
    constexpr Facing wall_facing{270.0F, 1, 0};
    const std::string dim = "lab:Overworld";
    constexpr BlockPos model_pos{4, 65, 3};
    constexpr BlockPos classic_pos{5, 65, 3};
    std::string full_rgba(64 * 64 * 4, '\x7f');
    full_rgba.back() = '\x01';
    const auto full_classic = captureTexture(full_rgba, 64, 64, 4, true);
    require(full_classic && full_classic->classic, "generate complete classic store fixture");
    const auto model = decodeBedrockGlb(fixtureGlb());
    require(model.has_value(), "generate Bedrock store fixture");
    std::string model_key;
    std::string key;
    {
        Store store(file.path);
        const auto saved = store.savePersona(snapshot);
        require(saved && isPersonaKey(*saved) && store.hasSkin(*saved), "save a content-addressed Persona");
        key = *saved;
        snapshot.skin_id = "alternate-cosmetic-id";
        snapshot.full_id = "alternate-full-id";
        require(store.savePersona(snapshot) == saved, "identical visuals keep one stable key");
        snapshot.persona = false;
        require(!store.savePersona(snapshot), "do not save a classic skin as Persona");
        store.setHead(dim, floor, Head{key, floor_facing});
        store.setHead(dim, wall, Head{key, wall_facing});
        const auto saved_model = store.saveModel(*model);
        require(saved_model && isModelKey(*saved_model) && store.hasSkin(*saved_model) &&
                    store.saveModel(*model) == saved_model && !store.saveModel({"{}", "not an atlas"}),
                "save and deduplicate model snapshot in the existing skins table");
        model_key = *saved_model;
        store.setHead(dim, model_pos, Head{model_key, wall_facing});
        store.saveSkin(*full_classic);
        store.setHead(dim, classic_pos, Head{full_classic->key, wall_facing});
    }
    {
        Store store(file.path);  // Simulate restart and repeat schema initialization.
        const auto recovered = store.loadModel(model_key);
        require(recovered && recovered->geometry == model->geometry && recovered->rgba == model->rgba &&
                    store.loadSkin(model_key) == "" && !store.loadPersona(model_key) && !store.loadModel(key),
                "reload geometry and atlas without treating either source as the other");
        const auto placements = store.loadChunk(dim, chunkPosition(model_pos));
        require(std::ranges::find(placements, std::pair{model_pos, Head{model_key, wall_facing}}) !=
                    placements.end(),
                "restore a wall-mounted offline model placement");
        const auto model_packets = wire::spawnModel(uuid, 612, modelPosition(model_pos, wall_facing),
                                                    wall_facing.yaw, model_key, *recovered, "26.60");
        const auto views = readAppearances(model_packets[0].id, model_packets[0].payload);
        require(model_packets[0].id == wire::PacketId::PlayerList && views && views->size() == 1 &&
                    views->front().source == uuid && views->front().skin_id == "enderskull:" + model_key &&
                    views->front().skin_id == views->front().full_id && !views->front().persona &&
                    views->front().before_full_id.find(recovered->geometry) != std::string_view::npos &&
                    views->front().before_full_id.find(recovered->rgba) != std::string_view::npos &&
                    model_packets[1].id == wire::PacketId::AddPlayer &&
                    wire::addedPlayerRuntimeId(model_packets[1].payload) == 612,
                "preload the geometry and atlas without presenting the source player's identity");
        const auto classic = store.loadSkin("legacy");
        require(classic && textureWidth(classic->size()) == 64 && !store.loadPersona("legacy") &&
                    !store.loadAnimatedPersona("legacy") && !store.loadClassicSkin("legacy"),
                "migration must preserve legacy RGBA");
        const auto restored_classic = store.loadClassicSkin(full_classic->key);
        require(restored_classic && restored_classic->slim && restored_classic->rgba == full_rgba &&
                    store.loadSkin(full_classic->key) == full_classic->rgba && !store.loadClassicSkin(key) &&
                    !store.loadClassicSkin(model_key),
                "restore full classic RGBA and arm shape independently of Persona and offline models");
        const auto classic_wire = wire::serializeClassicSkin(
            full_classic->key, restored_classic->rgba, wire::kSkinEngineVersion, restored_classic->slim);
        require(classic_wire.has_value(), "serialize complete classic skin");
        const auto classic_packets = wire::spawnPlacedPersona(
            uuid, 613, classic_pos, wall_facing, *classic_wire, wire::PersonaPlacement::Animated);
        const auto classic_views = readAppearances(classic_packets[0].id, classic_packets[0].payload);
        require(classic_views && classic_views->size() == 1 && !classic_views->front().persona &&
                    classic_views->front().before_full_id.find(full_rgba) != std::string_view::npos &&
                    classic_packets[1].payload.compare(77, 4, "\x6f\x12\x03\x3b", 4) == 0,
                "replay the full classic atlas in the no-pack placement configuration at positive 0.002");
        const auto entries = store.loadChunk(dim, {0, 0});
        require(entries.size() == 5 &&
                    std::ranges::find(entries, std::pair{floor, Head{key, floor_facing}}) != entries.end() &&
                    std::ranges::find(entries, std::pair{wall, Head{key, wall_facing}}) != entries.end() &&
                    std::ranges::find(entries, std::pair{classic_pos, Head{full_classic->key,
                                                                           wall_facing}}) != entries.end(),
                "floor and wall positions, directions and asset keys survive reopening");

        const auto data = store.loadPersona(key);
        require(data && data->find("source-profile-hash") == std::string::npos &&
                    data->find("alternate-cosmetic-id") == std::string::npos &&
                    data->find("persona-asset") == std::string::npos,
                "the persisted packet contains no source account fields or original skin IDs");
        auto tampered = *data;
        tampered[tampered.size() - kUntrustedAvatarTail.size()] = '\x01';
        require(!validStoredPersona(key, tampered) && !validStoredPersona(key, *data + 'x') &&
                    !validStoredPersona(key, std::string_view(*data).substr(0, data->size() - 1)),
                "reject trust changes and malformed snapshots");
        tampered = *data;
        tampered.at(tampered.find("hair-product")) = 'H';
        require(!validStoredPersona(key, tampered), "reject visual data not matching the saved digest");

        const auto packets = wire::spawnPlacedPersona(uuid, 777, wall, wall_facing, *data);
        require(packets[0].id == wire::PacketId::PlayerList && packets[1].id == wire::PacketId::AddPlayer,
                "preload the original skin before spawning the masked actor");
        const auto replayed = readAppearances(packets[0].id, packets[0].payload);
        require(replayed && replayed->size() == 1, "decode the restored player list");
        const auto &skin = replayed->front();
        require(skin.skin_id == key && skin.full_id == key && skin.persona &&
                    skin.before_full_id == source->front().before_full_id &&
                    skin.after_full_id == source->front().after_full_id,
                "restored actor replays the exact same geometry, RGBA, animation, pieces and tint bytes");
        const auto marker = markVariantBytes(wire::kPlacedHeadMark);
        require(wire::kPlacedHeadMark != wire::kHeadMaskMark && packets[1].payload.at(65) == '\x06' &&
                    packets[1].payload.compare(81, marker.size(), marker) == 0,
                "the placed actor carries the placement-only mask marker");

        auto with_cape = previewAppearance(source->front());
        std::string cape = wireField("test-cape");
        cape.append("\x19\0\0\0", 4);
        cape.append(kAvatarSourceWire);
        cape += '\x01';
        cape += wireField("cape-product");
        const auto at = with_cape.after_full_id.find("hair-product");
        require(at != std::string::npos && with_cape.after_full_id.at(5) == '\x01', "one original piece");
        with_cape.after_full_id.insert(at + std::string_view("hair-product").size(), cape);
        with_cape.after_full_id[5] = '\x02';
        const auto cape_key = avatarSkinId(with_cape.before_full_id, with_cape.after_full_id, true);
        const auto preserved = wire::serializePersonaSkin(with_cape, cape_key);
        const auto animated = prepareAnimatedPersona(cape_key, preserved);
        require(animated == data && store.loadPersona(key) == data && validStoredPersona(cape_key, preserved),
                "remove only the cape piece, adjust the cache IDs, keep the stored snapshot untouched");
        require(store.savePersona(with_cape) == cape_key && store.loadPersona(cape_key) == preserved &&
                    store.loadAnimatedPersona(cape_key) == animated && store.loadAnimatedPersona(key) == data,
                "load only the selected render variant, without changing the persisted data");
        require(!prepareAnimatedPersona(key, tampered), "reject a corrupted snapshot");

        for (const auto &[pos, facing] : {std::pair{floor, floor_facing}, std::pair{wall, wall_facing}}) {
            const auto result =
                wire::spawnPlacedPersona(uuid, 777, pos, facing, *animated, wire::PersonaPlacement::Animated);
            require(result[0].id == wire::PacketId::PlayerList && result[1].id == wire::PacketId::AddPlayer &&
                        result[1].payload.at(65) == '\x05' &&
                        result[1].payload.compare(77, 4, "\x6f\x12\x03\x3b", 4) == 0,
                    "replay the no-pack actor at positive 0.002, without a mask marker");
        }

        const auto f = animatedPersonaPosition(floor, floor_facing);
        const auto w = animatedPersonaPosition(wall, wall_facing);
        const auto north = animatedPersonaPosition(wall, {180, 0, -1});
        require(f.x == 2.5F && f.y == 64.0F && f.z == 3.5F && w.x == 3.25F && w.y == 65.234375F &&
                    w.z == 3.5F && north.x == 3.5F && north.y == w.y && north.z == 3.75F,
                "ground and wall align to the native block footprint independently");

        const auto animations = wire::animatePersonaHead(777);
        constexpr std::array<std::string_view, 3> clips{"animation.horse.baby_transform",
                                                        "animation.horse.v2.baby_transform",
                                                        "animation.horse.v2.baby_transform"};
        constexpr std::array<std::string_view, 3> controllers{"__runtime_controller", "esk_fit_a",
                                                              "esk_fit_b"};
        for (std::size_t i = 0; i < clips.size(); ++i) {
            const auto expected = wireField(clips[i]) + wireField("default") + wireField("0") +
                                  std::string("\x0d\0\0\0", 4) + wireField(controllers[i]) +
                                  std::string("\0\0\0\0\x01\x89\x06", 7);
            require(animations[i].id == wire::PacketId::AnimateEntity && animations[i].payload == expected,
                    "fixed stock animation, independent controller and only the fake actor as target");
        }

        ChunkCache cache;
        cache.load(dim, {0, 0});
        const auto nearby = cache.nearby(
            dim, {2, 64, 3}, 24, 16, [&](ChunkPos chunk) { return store.loadChunk(dim, chunk); },
            [](BlockPos, const Head &) { return true; });
        require(nearby.contains(floor) && nearby.contains(wall) && nearby.contains(legacy) &&
                    nearby.contains(classic_pos),
                "ordinary and Persona heads can coexist without a pack");
        store.eraseHead(dim, floor);
    }
    {
        Store store(file.path);
        const auto entries = store.loadChunk(dim, {0, 0});
        require(entries.size() == 4 && store.loadPersona(key) &&
                    std::ranges::find(entries, std::pair{wall, Head{key, wall_facing}}) != entries.end() &&
                    std::ranges::find(entries, floor, &ChunkHeads::value_type::first) == entries.end(),
                "breaking a head persists without deleting a shared appearance");
    }
    {
        sqlite3 *db = nullptr;
        const auto path = file.path.u8string();
        const auto opened = sqlite3_open(reinterpret_cast<const char *>(path.c_str()), &db);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard(db, sqlite3_close);
        require(opened == SQLITE_OK &&
                    sqlite3_exec(db, "UPDATE skins SET persona_v1=substr(persona_v1,1,length(persona_v1)-1)",
                                 nullptr, nullptr, nullptr) == SQLITE_OK,
                "truncate Persona blobs without changing their keys or placements");
        const Store store(file.path);
        require(store.hasSkin(key) && !store.loadPersona(key) && !store.loadAnimatedPersona(key),
                "neither render variant may bypass validation of a corrupt stored Persona");
    }
}

void testAvatarGolden(wire::PacketId id, const char *path)
{
    std::ifstream file(path, std::ios::binary);
    require(file.good(), "open external protocol payload");
    const std::string payload(std::istreambuf_iterator<char>{file}, {});
    const auto captures = enderskull::readAppearances(id, payload);
    require(captures && captures->size() == 1 && captures->front().persona,
            "external wire golden must decode one full Persona appearance");
    const auto preview = enderskull::previewAppearance(captures->front());
    const auto packets = wire::spawnAvatar(enderskull::randomActorUuid(), 777, {0, 64, 0}, 0, preview);
    const auto rendered = enderskull::readAppearances(packets[0].id, packets[0].payload);
    require(rendered && rendered->size() == 1 && rendered->front().persona &&
                rendered->front().before_full_id == captures->front().before_full_id &&
                rendered->front().after_full_id == captures->front().after_full_id &&
                rendered->front().skin_id == rendered->front().full_id &&
                packets[0].payload.find(kPreviewIdentity) != std::string::npos,
            "external fixture keeps render fields after rekeying");
}

void testJavaLive()
{
    using namespace enderskull;
    const auto name = loadJavaSkin(*makeJavaKey(JavaSource::Player, "Notch"));
    if (const auto *error = std::get_if<JavaError>(&name)) {
        throw std::runtime_error("Mojang account smoke test failed with error " +
                                 std::to_string(static_cast<int>(*error)));
    }
    const auto &player = std::get<JavaSkin>(name);
    require(player.player_name == "Notch" && player.texture.rgba.size() == 64 * 64 * 4,
            "Mojang resolves public account, CDN PNG and snapshot");
    const auto direct = loadJavaSkin(*makeJavaKey(
        JavaSource::Texture, "292009a4925b58f02c77dadc3ecef07ea4c7472f64e0fdc32ce5522489362680"));
    require(std::holds_alternative<JavaSkin>(direct), "Mojang CDN texture smoke test");
    std::cout << "Mojang: " << player.player_name << ", 64x64 RGBA, " << player.texture.key << '\n';
    std::cout << "CDN texture: " << std::get<JavaSkin>(direct).texture.key << '\n';
}

void testEquipment()
{
    using namespace enderskull;
    constexpr std::uint64_t player = 333;
    const std::string packet("\xcd\x02\0\0\0\0\0", 7);  // Runtime ID and five empty armor descriptors.
    const auto target = wire::armorOwnerRuntimeId(packet);
    require(target && *target == player &&
                !wire::armorOwnerRuntimeId(std::string_view(packet).substr(0, 6)) &&
                !wire::armorOwnerRuntimeId(std::string(6, '\0')) &&
                !wire::armorOwnerRuntimeId(std::string(10, '\x80') + packet),
            "read the armor target from 2225, not the event recipient");

    EquipmentChanges changes;
    changes.watch(player);
    require(changes.take() == EquipmentChanges::Ids{player}, "read the helmet after join or reset");
    changes.mark(444);
    require(changes.take().empty(), "ignore armor broadcasts for non-player actors");
    changes.mark(*target);
    changes.mark(*target);
    require(changes.take() == EquipmentChanges::Ids{player} && changes.take().empty(),
            "fan-out broadcasts coalesce into one authoritative slot read");
    changes.mark(player);
    changes.forget(player);
    require(changes.take().empty(), "discard pending changes at disconnect");

    HelmetWear helmet;
    std::uint64_t seq = 0;
    int reads = 0;
    const auto load = [&](std::string_view key) -> std::optional<std::string> {
        ++reads;
        return key == "missing" ? std::nullopt : std::optional{std::string(key)};
    };
    helmet.update(std::nullopt, seq, load);
    require(!helmet.visual() && reads == 0, "holding a skull does not fill the helmet slot");
    helmet.update("head-A", seq, load);
    helmet.update("head-A", seq, load);
    require(helmet.visual() == "head-A" && helmet.revision() == 1 && reads == 1,
            "a repeated armor broadcast does not re-read or respawn an unchanged head");
    helmet.update("head-B", seq, load);
    require(helmet.visual() == "head-B" && helmet.revision() == 2 && reads == 2,
            "swapping tagged heads produces a fresh visual generation");
    helmet.update("missing", seq, load);
    helmet.update("missing", seq, load);
    require(!helmet.visual() && helmet.revision() == 0 && reads == 3,
            "an unavailable snapshot retires the old visual and falls back to native equipment");
    helmet.update("head-A", seq, load);
    helmet.reset();
    helmet.update("head-A", seq, load);
    require(helmet.visual() == "head-A" && helmet.revision() == 4,
            "re-read retained head on rejoin or reset");
    helmet.update(std::nullopt, seq, load);
    require(!helmet.visual() && seq == 4, "unequip or switch to a non-Persona helmet");
    require(!otherWearClient(player, player, false) && !otherWearClient(444, player, true) &&
                otherWearClient(444, player, false),
            "the wearer and every subclient on that connection are excluded");
}

void testWear()
{
    using namespace enderskull;
    constexpr ActorId id = (ActorId{1} << 61) + 42;
    const auto pose = wearPose({1.0F, 64.0F, 3.0F}, -25.0F, 450.0F);
    require(pose && pose->origin.y == 65.5F && pose->yaw == 90.0F && pose->pitch == -25.0F,
            "standing head anchor and look angles");
    require(!wearPose({0.0F, std::numeric_limits<float>::quiet_NaN(), 0.0F}, 0.0F, 0.0F),
            "reject unset or non-finite location");

    const auto spawn = wire::spawnWornPersona(kAvatarSource, id, *pose, "skin");
    require(spawn[0].id == wire::PacketId::PlayerList && spawn[1].id == wire::PacketId::AddPlayer &&
                wire::addedPlayerRuntimeId(spawn[1].payload) == id &&
                !wire::addedPlayerRuntimeId(std::string_view(spawn[1].payload).substr(0, 16)),
            "preload a separate fake identity before sending the actor");
    const auto movement = wire::moveWornPersona(42, *pose);
    auto expected = std::string("\x2a", 1);
    for (float value : {1.0F, 65.5F + 1.62F, 3.0F, -25.0F, 90.0F, 90.0F}) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (unsigned shift : {0U, 8U, 16U, 24U}) {
            expected += static_cast<char>((bits >> shift) & 255U);
        }
    }
    require(movement.id == wire::PacketId::MovePlayer && movement.payload == expected + std::string(5, '\0'),
            "2225 MovePlayer Normal: only the fake ID, separate Y basis, no link or teleport");
    require(wire::removedActorId(wire::remove(-41).payload) == -41 &&
                wire::removedActorId(wire::remove(id).payload) == id &&
                !wire::removedActorId(wire::remove(id).payload + 'x'),
            "RemoveActor is signed unique ID, not a MovePlayer runtime ID");

    WearView view;
    WearTargets targets{{333, {1, *pose, "skin"}}};  // Never address the real player's runtime ID.
    std::vector<std::pair<char, ActorId>> events;
    auto next = id;
    const auto run = [&](std::uint64_t tick, std::uint64_t viewer = 334) {
        view.refresh(
            viewer, targets, next, tick,
            [&](ActorId actor, const WearTarget &) {
                events.emplace_back('s', actor);
                return WearActor{kAvatarSource, actor};
            },
            [&](ActorId actor, const WearPose &) {
                require(actor != 333, "move only the observer's fake actor");
                events.emplace_back('m', actor);
            },
            [&](ActorId actor) { events.emplace_back('r', actor); },
            [&](ActorId actor) { events.emplace_back('a', actor); },
            [&](const WearActor &actor) { events.emplace_back('x', actor.id); });
    };
    run(1, 333);  // Even a mistaken self target cannot spawn any actor on the wearer's client.
    require(events.empty() && next == id, "no wearer spawn");
    run(1);
    run(4);
    targets.begin()->second.pose.pitch = -11.0F;  // Rotate without walking, before the reveal.
    run(5);
    run(21);
    run(31);
    run(32);
    targets.begin()->second.pose.origin.x += 0.25F;
    run(33);
    targets.begin()->second.pose.origin.x += 10.0F;
    run(34);
    ++targets.begin()->second.revision;
    run(35);  // Equip a different head before the previous skin warms up.
    targets.clear();
    run(65);
    const decltype(events) wanted{{'s', id}, {'m', id},     {'r', id},     {'a', id},     {'m', id},
                                  {'x', id}, {'s', id + 1}, {'x', id + 1}, {'s', id + 2}, {'x', id + 2}};
    require(events == wanted, "idle, look, reveal, teleport rebuild, swap and unequip cancel old packets");
}

void testView()
{
    using Event = std::pair<char, ActorId>;
    std::vector<Event> events;
    enderskull::HeadView view;
    ActorId next = 300;
    const enderskull::NearbyHeads placement{{{2, 64, -3}, {"skin", {180.0F, 0, 0}}}};
    auto remove = [&](const enderskull::HeadActor &actor) { events.emplace_back('x', actor.id); };
    std::uint64_t frame = 0;
    auto refresh = [&](const enderskull::NearbyHeads &wanted) {
        view.refresh(
            wanted, next, ++frame,
            [&](ActorId id, BlockPos, const Head &) {
                events.emplace_back('s', id);
                return std::optional{enderskull::HeadActor{id, frame + 1, {}}};
            },
            [&](ActorId id) { events.emplace_back('r', id); }, remove);
    };
    refresh(placement);
    require(events == std::vector<Event>{{'s', 300}}, "reveal during spawn");
    view.clear(remove);  // Switch dimension before the reveal tick.
    refresh(placement);
    refresh(placement);
    refresh({});
    require(events == std::vector<Event>{{'s', 300}, {'x', 300}, {'s', 301}, {'r', 301}, {'x', 301}},
            "reveal once, discard old dimension actor, then remove");

    events.clear();
    refresh(placement);
    refresh({});  // Break or unload during the reveal delay.
    require(events == std::vector<Event>{{'s', 302}, {'x', 302}}, "removal must cancel reveal");

    events.clear();
    const auto persona_refresh = [&](const enderskull::NearbyHeads &wanted, std::uint64_t now) {
        view.refresh(
            wanted, next, now,
            [&](ActorId id, BlockPos, const Head &) {
                events.emplace_back('s', id);
                return std::optional{enderskull::HeadActor{id, now + 4, kAvatarSource, now + 6}};
            },
            [&](ActorId id) { events.emplace_back('r', id); },
            [&](const enderskull::HeadActor &actor) {
                require(actor.list_entry == kAvatarSource, "the correct list entry is cleaned up");
                remove(actor);
            },
            [&](ActorId id) { events.emplace_back('a', id); });
    };
    persona_refresh(placement, 20);
    persona_refresh(placement, 23);
    require(events == std::vector<Event>{{'s', 303}}, "Persona waits for its delayed reveal");
    persona_refresh({}, 24);
    require(events == std::vector<Event>{{'s', 303}, {'x', 303}}, "unload cancels a due Persona reveal");
    events.clear();
    persona_refresh(placement, 30);
    persona_refresh(placement, 34);
    persona_refresh({}, 36);
    require(events == std::vector<Event>{{'s', 304}, {'r', 304}, {'x', 304}},
            "a break cancels a due animation before sending");
    events.clear();
    persona_refresh(placement, 40);
    persona_refresh(placement, 44);
    persona_refresh(placement, 46);
    persona_refresh(placement, 47);
    persona_refresh({}, 48);
    require(events == std::vector<Event>{{'s', 305}, {'r', 305}, {'a', 305}, {'x', 305}},
            "reveal first, send animations once, then clean both fake actor and list entry");
}

}  // namespace

int main(int argc, char **argv)
{
    const std::pair<std::string_view, void (*)()> tests[]{
        {"messages", testMessages},
        {"orientation", testOrientation},
        {"texture", testTexture},
        {"packets", testPackets},
        {"store", testStore},
        {"view", testView},
        {"wear", testWear},
        {"equipment", testEquipment},
        {"chunks", testChunks},
        {"java", testJava},
        {"bedrock_lookup", testBedrockLookup},
        {"bedrock_model", testBedrockModel},
        {"java_queue", testJavaQueue},
        {"avatar_wire", testAvatarWire},
        {"avatar_capture", testAvatarCapture},
        {"head_mask", testHeadMask},
        {"placed_persona", testPlacedPersona},
        {"java_live", testJavaLive},
    };
    try {
        if (argc == 4 && std::string_view(argv[1]) == "avatar_golden") {
            testAvatarGolden(static_cast<wire::PacketId>(std::stoi(argv[2])), argv[3]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "bedrock_glb") {
            testBedrockGlbFile(argv[2]);
            return 0;
        }
        for (const auto &[name, test] : tests) {
            if (argc == 2 && name == argv[1]) {
                test();
                return 0;
            }
        }
        throw std::invalid_argument("Select one EnderSkull test.");
    }
    catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
