using System.IO;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Text.Json;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using GlidepathManager.Models;

namespace GlidepathManager.Services;

/// <summary>
/// Cover art (600x900 grid) and banner art (hero) per game, cached on disk.
/// Order: a picture the user chose, the cache, SteamGridDB (needs the user's own API key),
/// then Steam's store images (by app id, or found by name with the store search).
/// </summary>
public class CoverService
{
    private readonly AppPaths _paths;
    private readonly Func<string> _sgdbKey;
    private static readonly HttpClient Http = CreateClient();
    private static readonly SemaphoreSlim Gate = new(4);
    private static readonly TimeSpan RetryMissingAfter = TimeSpan.FromDays(3);

    public CoverService(AppPaths paths, Func<string> sgdbKey)
    {
        _paths = paths;
        _sgdbKey = sgdbKey;
    }

    static HttpClient CreateClient()
    {
        var c = new HttpClient { Timeout = TimeSpan.FromSeconds(20) };
        c.DefaultRequestHeaders.UserAgent.Add(new ProductInfoHeaderValue("GlidepathManager", "1.0"));
        return c;
    }

    string CoverFile(GameEntry g) => Path.Combine(_paths.CoversDir, $"{Safe(g.Id)}.cover.img");
    string HeroFile(GameEntry g) => Path.Combine(_paths.CoversDir, $"{Safe(g.Id)}.hero.img");
    string CustomFile(GameEntry g) => Path.Combine(_paths.CoversDir, $"{Safe(g.Id)}.custom.img");
    static string Missing(string file) => file + ".missing";
    static string Safe(string id) => string.Concat(id.Select(ch => Path.GetInvalidFileNameChars().Contains(ch) ? '_' : ch));

    public async Task LoadAsync(GameEntry g, bool force = false)
    {
        g.CoverLoading = true;
        try
        {
            string custom = CustomFile(g);
            string cover = CoverFile(g), hero = HeroFile(g);
            if (force)
                foreach (var f in new[] { cover, hero, Missing(cover), Missing(hero) })
                    TryDelete(f);

            // show what's cached at once
            // decoded off the window's thread (a 1920 px picture per game adds up); the pictures are frozen, so safe to hand over
            var (cachedCover, cachedHero) = await Task.Run(() => (
                File.Exists(custom) ? Load(custom, 420) : File.Exists(cover) ? Load(cover, 420) : null,
                File.Exists(hero) ? Load(hero, 1920) : null));
            if (cachedCover != null) g.Cover = cachedCover;
            if (cachedHero != null) g.Hero = cachedHero;

            bool needCover = !File.Exists(custom) && !File.Exists(cover) && ShouldTry(cover);
            bool needHero = !File.Exists(hero) && ShouldTry(hero);
            if (!needCover && !needHero) return;

            await Gate.WaitAsync();
            try
            {
                s_netError = false;   // one game at a time (Gate): set by any failed connection below
                var (coverUrls, heroUrls) = await FindUrlsAsync(g, needCover, needHero);
                if (needCover)
                {
                    if (await DownloadFirstAsync(coverUrls, cover)) g.Cover = Load(cover, 420);
                    else if (!s_netError) MarkMissing(cover);   // offline is not "no picture": try again next start
                }
                if (needHero)
                {
                    if (await DownloadFirstAsync(heroUrls, hero)) g.Hero = Load(hero, 1920);
                    else if (!s_netError) MarkMissing(hero);
                }
            }
            finally { Gate.Release(); }
        }
        catch { /* offline or blocked: the card shows the game's initials */ }
        finally { g.CoverLoading = false; }
    }

    public void SetCustomCover(GameEntry g, string imagePath)
    {
        File.Copy(imagePath, CustomFile(g), true);
        g.Cover = Load(CustomFile(g), 420);
    }

    public void ClearCustomCover(GameEntry g) => TryDelete(CustomFile(g));

    async Task<(List<string> covers, List<string> heroes)> FindUrlsAsync(GameEntry g, bool needCover, bool needHero)
    {
        var covers = new List<string>();
        var heroes = new List<string>();
        string key = _sgdbKey().Trim();

        if (key.Length > 0)
        {
            try
            {
                string? gamePart = null;
                if (g.SteamAppId is int sid) gamePart = $"steam/{sid}";
                else
                {
                    var search = await SgdbGetAsync(key, $"search/autocomplete/{Uri.EscapeDataString(SearchName(g.Name))}");
                    if (search is { } s && s.ValueKind == JsonValueKind.Array && s.GetArrayLength() > 0)
                        gamePart = $"game/{s[0].GetProperty("id").GetInt32()}";
                }
                if (gamePart != null)
                {
                    if (needCover) covers.AddRange(Urls(await SgdbGetAsync(key, $"grids/{gamePart}?dimensions=600x900,342x482,660x930&types=static&nsfw=false&humor=false")));
                    if (needHero) heroes.AddRange(Urls(await SgdbGetAsync(key, $"heroes/{gamePart}?types=static&nsfw=false&humor=false")));
                }
            }
            catch (Exception ex) { NoteNet(ex); /* bad key or offline: fall back to Steam */ }
        }

        // Steam: the store API gives the real (hashed) artwork addresses. Games bought elsewhere
        // still usually have a Steam page, so look the name up when there's no app id.
        int? steamId = g.SteamAppId ?? await SteamSearchAsync(g.Name);
        if (steamId is int sidAssets)
        {
            try
            {
                var (c, h) = await SteamAssetsAsync(sidAssets);
                covers.AddRange(c);
                heroes.AddRange(h);
            }
            catch (Exception ex) { NoteNet(ex); }
        }

        if (steamId is int id)
        {
            covers.Add($"https://shared.steamstatic.com/store_item_assets/steam/apps/{id}/library_600x900_2x.jpg");
            covers.Add($"https://cdn.cloudflare.steamstatic.com/steam/apps/{id}/library_600x900_2x.jpg");
            covers.Add($"https://cdn.cloudflare.steamstatic.com/steam/apps/{id}/library_600x900.jpg");
            heroes.Add($"https://shared.steamstatic.com/store_item_assets/steam/apps/{id}/library_hero.jpg");
            heroes.Add($"https://cdn.cloudflare.steamstatic.com/steam/apps/{id}/library_hero.jpg");
        }
        return (covers, heroes);
    }

    static async Task<(List<string> covers, List<string> heroes)> SteamAssetsAsync(int appId)
    {
        var covers = new List<string>();
        var heroes = new List<string>();
        string input = $"{{\"ids\":[{{\"appid\":{appId}}}],\"context\":{{\"language\":\"english\",\"country_code\":\"US\"}},\"data_request\":{{\"include_assets\":true}}}}";
        string url = "https://api.steampowered.com/IStoreBrowseService/GetItems/v1/?input_json=" + Uri.EscapeDataString(input);
        using var doc = JsonDocument.Parse(await Http.GetStringAsync(url));
        if (!doc.RootElement.TryGetProperty("response", out var resp) || !resp.TryGetProperty("store_items", out var items) ||
            items.GetArrayLength() == 0 || !items[0].TryGetProperty("assets", out var a)) return (covers, heroes);
        string format = a.TryGetProperty("asset_url_format", out var f) ? f.GetString() ?? "" : "";
        if (format.Length == 0) return (covers, heroes);
        string Url(string prop) => a.TryGetProperty(prop, out var v) && v.GetString() is string file && file.Length > 0
            ? "https://shared.steamstatic.com/store_item_assets/" + format.Replace("${FILENAME}", file) : "";
        foreach (var u in new[] { Url("library_capsule_2x"), Url("library_capsule") }) if (u.Length > 0) covers.Add(u);
        foreach (var u in new[] { Url("library_hero"), Url("library_hero_2x") }) if (u.Length > 0) heroes.Add(u);
        return (covers, heroes);
    }

    /// <summary>Finds a game's Steam app id from its name with the public store search (exact-ish matches only).</summary>
    static async Task<int?> SteamSearchAsync(string name)
    {
        try
        {
            string term = SearchName(name);
            string url = $"https://store.steampowered.com/api/storesearch/?term={Uri.EscapeDataString(term)}&cc=US&l=english";
            using var doc = JsonDocument.Parse(await Http.GetStringAsync(url));
            if (!doc.RootElement.TryGetProperty("items", out var items)) return null;
            string want = Simple(term);
            foreach (var item in items.EnumerateArray())
            {
                string found = Simple(item.GetProperty("name").GetString() ?? "");
                if (found.Length > 0 && (found == want || found.Contains(want) || want.Contains(found)))
                    return item.GetProperty("id").GetInt32();
            }
        }
        catch (Exception ex) { NoteNet(ex); }
        return null;
    }

    static string Simple(string s) => string.Concat(s.ToLowerInvariant().Where(char.IsLetterOrDigit));

    static string SearchName(string name) => name.Replace("(Remake)", "").Replace(":", " ").Trim();

    static IEnumerable<string> Urls(JsonElement? data)
    {
        if (data is not { } d || d.ValueKind != JsonValueKind.Array) yield break;
        foreach (var item in d.EnumerateArray().Take(3))
            if (item.TryGetProperty("url", out var u) && u.GetString() is string s) yield return s;
    }

    static async Task<JsonElement?> SgdbGetAsync(string key, string path)
    {
        using var req = new HttpRequestMessage(HttpMethod.Get, "https://www.steamgriddb.com/api/v2/" + path);
        req.Headers.Authorization = new AuthenticationHeaderValue("Bearer", key);
        using var resp = await Http.SendAsync(req);
        if (!resp.IsSuccessStatusCode) return null;
        using var doc = JsonDocument.Parse(await resp.Content.ReadAsStringAsync());
        if (!doc.RootElement.TryGetProperty("data", out var data)) return null;
        return data.Clone();
    }

    /// <summary>Checks a SteamGridDB key: null = it works, otherwise what went wrong.</summary>
    public static async Task<string?> TestKeyAsync(string key)
    {
        try
        {
            using var req = new HttpRequestMessage(HttpMethod.Get, "https://www.steamgriddb.com/api/v2/grids/steam/1086940?dimensions=600x900");
            req.Headers.Authorization = new AuthenticationHeaderValue("Bearer", key.Trim());
            using var resp = await Http.SendAsync(req);
            if (resp.IsSuccessStatusCode) return null;
            return (int)resp.StatusCode == 401 ? "SteamGridDB didn't accept this key." : $"SteamGridDB answered {(int)resp.StatusCode}.";
        }
        catch (Exception ex) { return "Couldn't reach SteamGridDB: " + ex.Message; }
    }

    static async Task<bool> DownloadFirstAsync(IEnumerable<string> urls, string target)
    {
        foreach (string url in urls)
        {
            try
            {
                using var resp = await Http.GetAsync(url);
                if (!resp.IsSuccessStatusCode) continue;
                string? type = resp.Content.Headers.ContentType?.MediaType;
                if (type != null && !type.StartsWith("image/")) continue;
                byte[] bytes = await resp.Content.ReadAsByteArrayAsync();
                if (bytes.Length < 2048) continue;
                string tmp = target + ".tmp";
                await File.WriteAllBytesAsync(tmp, bytes);
                if (Load(tmp, 64) == null) { TryDelete(tmp); continue; }   // not a picture we can show
                File.Move(tmp, target, true);
                return true;
            }
            catch (Exception ex) { NoteNet(ex); }
        }
        return false;
    }

    static volatile bool s_netError;
    static void NoteNet(Exception ex) { if (ex is HttpRequestException || ex is TaskCanceledException || ex is System.Net.Sockets.SocketException) s_netError = true; }

    static bool ShouldTry(string file)
    {
        string m = Missing(file);
        return !File.Exists(m) || DateTime.UtcNow - File.GetLastWriteTimeUtc(m) > RetryMissingAfter;
    }

    static void MarkMissing(string file) { try { File.WriteAllText(Missing(file), ""); } catch { } }
    static void TryDelete(string f) { try { if (File.Exists(f)) File.Delete(f); } catch { } }

    public static ImageSource? Load(string path, int decodeWidth)
    {
        try
        {
            using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite);
            var bmp = new BitmapImage();
            bmp.BeginInit();
            bmp.CacheOption = BitmapCacheOption.OnLoad;
            bmp.DecodePixelWidth = decodeWidth;
            bmp.StreamSource = fs;
            bmp.EndInit();
            bmp.Freeze();
            return bmp;
        }
        catch { return null; }
    }
}

public class AppSettingsService
{
    private readonly AppPaths _paths;
    public AppSettings Current { get; private set; } = new();

    public AppSettingsService(AppPaths paths)
    {
        _paths = paths;
        try
        {
            if (File.Exists(paths.SettingsPath))
                Current = JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(paths.SettingsPath)) ?? new();
        }
        catch { Current = new(); }
    }

    public void Save() =>
        File.WriteAllText(_paths.SettingsPath, JsonSerializer.Serialize(Current, new JsonSerializerOptions { WriteIndented = true }));
}
