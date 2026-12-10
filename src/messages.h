#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>

namespace enderskull::messages {

enum class Language {
    English,
    Chinese
};

[[nodiscard]] constexpr Language fromLocale(std::string_view locale) noexcept
{
    const auto primary = locale.substr(0, locale.find_first_of("_-"));
    return primary.size() == 2 && (primary[0] == 'z' || primary[0] == 'Z') &&
                   (primary[1] == 'h' || primary[1] == 'H')
               ? Language::Chinese
               : Language::English;
}

struct Text {
    std::string_view english, chinese;

    [[nodiscard]] constexpr std::string_view get(Language language) const noexcept
    {
        return language == Language::Chinese ? chinese : english;
    }
};

// Check both translations against the argument types at compile time.
template <typename... Args> struct Format {
    std::format_string<const Args &...> english, chinese;

    [[nodiscard]] std::string get(Language language, const Args &...args) const
    {
        return std::format(language == Language::Chinese ? chinese : english, args...);
    }
};

inline constexpr Text kHelp[]{
    {"/sk — Get your own Bedrock head.", "/sk — 获取自己的 Bedrock 头颅。"},
    {"/sk bedrock [Xbox gamertag] — Get a Bedrock head. Offline lookup depends on server settings.",
     "/sk bedrock [Xbox 昵称] — 获取 Bedrock 头颅。离线查询需服主开启。"},
    {"/sk java <username> — Get a Java player's head, even if they are offline.",
     "/sk java <用户名> — 获取 Java 玩家头颅，无需在线。"},
    {"/sk texture <hash or Mojang URL> — Get a head from a Java skin texture.",
     "/sk texture <哈希或 Mojang URL> — 用指定材质获取头颅。"},
};

inline constexpr Text kAvatarHelp[]{
    {"/sk avatar [online player] — Preview a player's full appearance.",
     "/sk avatar [在线玩家名] — 预览玩家的全身外观。"},
    {"/sk avatar head|full [online player] — Switch preview modes. Head mode requires the Head Mask pack.",
     "/sk avatar head|full [在线玩家名] — 切换头部或全身预览。头部模式需要遮罩资源包。"},
    {"/sk avatar give [online player] — Get a placeable Persona head.",
     "/sk avatar give [在线玩家名] — 获取可放置的 Persona 头颅。"},
    {"/sk avatar rejoin — Rejoin to capture your current appearance.",
     "/sk avatar rejoin — 重连以采集自己的当前外观。"},
    {"/sk avatar clear — Clear the preview and cancel any pending capture.",
     "/sk avatar clear — 清除预览并取消等待中的采集。"},
    {"/sk avatar original|named [online player] — Compare the original and separate preview skin IDs.",
     "/sk avatar original|named [在线玩家名] — 对照原始和独立的预览皮肤 ID。"},
};

inline constexpr Text kInGameOnly{"Run this command in-game.", "请在游戏内使用该指令。"};
inline constexpr Format<std::string_view> kUnsupportedClient{"Only Bedrock {} is supported.",
                                                             "当前仅支持 Bedrock {}。"};
inline constexpr Text kClientNotReady{"Your client is not ready yet. Try again shortly.",
                                      "客户端尚未就绪，请稍后重试。"};
inline constexpr Text kNoOnlinePlayer{"That Bedrock player is not online.", "找不到该在线 Bedrock 玩家。"};
inline constexpr Text kCreateFailed{"Could not create the head. Check the server log.",
                                    "生成头颅失败，请查看服务端日志。"};
inline constexpr Text kInventoryFull{"Your inventory is full.", "背包已满。"};
inline constexpr Format<std::string_view> kPlayerHead{"{}'s Head", "{} 的头颅"};
inline constexpr Format<std::string_view> kIssued{"Received: {}", "已发放：{}"};

inline constexpr Text kAvatarPermission{"You do not have permission to use Persona commands.",
                                        "你没有使用 Persona 指令的权限。"};
inline constexpr Text kAvatarCleared{"Cleared the appearance preview and any pending request.",
                                     "已清除外观预览或等待请求。"};
inline constexpr Text kHeadMaskRequired{
    "This connection did not load the EnderSkull Head Mask pack. Check the server setup, then rejoin.",
    "本次连接未加载必需的 EnderSkull Head Mask 资源包。请检查服务器配置后重连。"};
inline constexpr Text kAvatarBusy{"The appearance capture queue is full. Try again shortly.",
                                  "外观预览采集队列已满，请稍后重试。"};
inline constexpr Format<std::int64_t> kAvatarRejoin{
    "Disconnect and rejoin within {} seconds to capture your current appearance. No skin change is needed.",
    "请在 {} 秒内退出并重进服务器。只采集你当前外观，不需要换肤。"};
inline constexpr Format<std::string_view, std::int64_t> kAvatarWaiting{
    "Waiting for {}'s skin broadcast ({} seconds). Have them switch skins or ask another client to join.",
    "等待 {} 的皮肤广播（{} 秒）。请让来源玩家切换皮肤，或让另一客户端进服。"};
inline constexpr Text kAvatarTimeout{
    "No usable appearance was received. Request it again and have the source player switch skins.",
    "未收到该玩家可用的外观广播。请重新请求并让来源玩家切换皮肤。"};
inline constexpr Text kRejoinNoHeadMask{
    "The Head Mask pack was not loaded after rejoining. No Persona head or preview was created.",
    "重连时未加载头部遮罩资源包，未生成 Persona 头颅或预览。"};
inline constexpr Format<std::string_view, std::string_view, std::string_view, std::int64_t> kAvatarShown{
    "{} {} preview ({}; {} seconds). Only you can see it, and nothing is saved.",
    "已发送 {} {}预览（{}，{} 秒）。仅你可见，不写入存档。"};
inline constexpr Text kHeadOnly{"head-only", "头部"};
inline constexpr Text kFullBody{"full-body", "全身"};
inline constexpr Text kOriginalId{"original ID", "原 ID"};
inline constexpr Text kSeparateId{"separate ID", "独立 ID"};
inline constexpr Text kNotPersona{"That appearance is not Persona. Use /sk bedrock for classic skins.",
                                  "这不是 Persona 外观。普通皮肤请用 /sk bedrock。"};
inline constexpr Text kPersonaSaveFailed{"Could not save the Persona snapshot. No item was given.",
                                         "这份 Persona 外观无法保存，没有发放物品。"};
inline constexpr Text kPersonaHead{"Persona Head", "Persona 头颅"};

inline constexpr Text kOfflineDisabled{"That player is not online, and offline Bedrock lookups are disabled.",
                                       "找不到该在线玩家，服务器尚未开启离线 Bedrock 查询。"};
inline constexpr Text kInvalidGamertag{
    "Enter the full Xbox gamertag, including any #suffix. Put names with spaces in quotes.",
    "请输入完整的 Xbox 昵称；有空格时加双引号，有 #编号时一并输入。"};
inline constexpr Text kUnknownGamertag{"Xbox gamertag not found. Check the spelling and #suffix.",
                                       "没有查到该 Xbox 昵称，请核对拼写和 #编号。"};
inline constexpr Text kNoModel{"The Xbox account was found, but no public Bedrock model is available.",
                               "已找到 Xbox 账号，但没有可用的公开 Bedrock 模型。"};
inline constexpr Text kUnsupportedModel{
    "This public head model is unsupported. No flat image was substituted.",
    "此公开模型的头部格式暂不支持，未用平面头像替代。"};
inline constexpr Text kXboxUnavailable{"Xbox gamertag lookup is unavailable. Try again shortly.",
                                       "Xbox 昵称查询暂不可用，请稍后重试。"};
inline constexpr Text kModelUnavailable{
    "The public Bedrock model lookup is unavailable or timed out. Try again shortly.",
    "公开 Bedrock 模型查询暂不可用或已超时，请稍后重试。"};
inline constexpr Text kBedrockLookupFailed{"Could not look up the Bedrock head.", "查询 Bedrock 头颅失败。"};
inline constexpr Text kBedrockPending{"A Bedrock head request is already in progress.",
                                      "已有 Bedrock 头颅请求正在处理。"};
inline constexpr Text kBedrockBusy{"The Bedrock lookup queue is full. Try again shortly.",
                                   "Bedrock 查询队列已满，请稍后重试。"};
inline constexpr Text kBedrockSearching{"Looking up the offline Bedrock appearance…",
                                        "正在查询离线 Bedrock 外观…"};
inline constexpr Text kModelSaveFailed{"Could not save the Bedrock model. No item was given.",
                                       "Bedrock 模型无法保存，没有发放物品。"};
inline constexpr Text kUnsupportedBedrockSkin{
    "Only 64×32, 64×64 and 128×128 skins with standard UVs are supported.",
    "仅支持使用标准 UV 的 64×32、64×64、128×128 皮肤。"};

inline constexpr Text kBadJavaName{"A Java username must be 1–16 letters (A–Z), digits or underscores.",
                                   "Java 用户名只接受 1–16 位英文字母、数字或下划线。"};
inline constexpr Text kBadTextureInput{"Enter a Mojang texture hash or a textures.minecraft.net texture URL.",
                                       "请输入 Mojang 材质哈希或 textures.minecraft.net 的材质 URL。"};
inline constexpr Text kJavaPlayerNotFound{"Java player not found.", "找不到该 Java 玩家。"};
inline constexpr Text kJavaNoSkin{"That account has no usable public Java skin.",
                                  "该账户没有可用的公开 Java 皮肤。"};
inline constexpr Text kJavaTextureNotFound{"Mojang texture not found.", "找不到该 Mojang 材质。"};
inline constexpr Text kJavaInvalidTexture{"That texture is not a usable 64×32 or 64×64 Java skin PNG.",
                                          "该材质不是可用的 64×32 或 64×64 Java 皮肤 PNG。"};
inline constexpr Text kMojangUnavailable{"Mojang lookup is unavailable or timed out. Try again shortly.",
                                         "Mojang 查询暂不可用或已超时，请稍后重试。"};
inline constexpr Text kJavaLookupFailed{"Could not look up the Java skin.", "查询 Java 皮肤失败。"};
inline constexpr Text kJavaPending{"A Java head request is already in progress.",
                                   "已有 Java 头颅请求正在处理。"};
inline constexpr Text kJavaBusy{"The Java lookup queue is full. Try again shortly.",
                                "Java 查询队列已满，请稍后重试。"};
inline constexpr Text kJavaSearching{"Looking up the Java skin…", "正在查询 Java 皮肤…"};
inline constexpr Text kJavaTextureHead{"Java Texture Head", "Java 材质头颅"};

inline constexpr Format<std::string_view, int> kWorldRequired{
    "EnderSkull requires a loaded Bedrock {} world (protocol {}).",
    "EnderSkull 需要已加载的 Bedrock {} 世界（协议 {}）。"};
inline constexpr Text kOfflineEnabled{
    "Offline Bedrock lookup enabled (Geyser XUID resolution, Minecraft model).",
    "已开启离线 Bedrock 查询（Geyser 解析 XUID，Minecraft 提供模型）。"};
inline constexpr Format<std::string_view> kShutdownSaveFailed{
    "Could not save pending EnderSkull changes on shutdown: {}",
    "关闭时未能保存待写入的 EnderSkull 变更：{}"};
inline constexpr Format<std::string_view> kLogCreateFailed{"Could not create EnderSkull: {}",
                                                           "未能生成 EnderSkull 头颅：{}"};
inline constexpr Format<std::string_view> kRefreshWearFailed{"Could not refresh EnderSkull wear: {}",
                                                             "未能刷新 EnderSkull 穿戴：{}"};
inline constexpr Format<std::string_view> kRefreshFailed{"Could not refresh EnderSkull: {}",
                                                         "未能刷新 EnderSkull：{}"};

}  // namespace enderskull::messages
