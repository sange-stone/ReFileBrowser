using System.Text;
using Microsoft.Win32;

namespace ReFileBrowser;

public sealed class Bookmark
{
    public string Name;
    public string Path;
}

/// <summary>
/// 用户数据放在 %APPDATA%\ReFileBrowser\：bookmarks.txt（名称\t路径）、history.txt、settings.ini。
/// 第一次运行时从 360 文件夹导入收藏、地址历史和窗口大小。
/// </summary>
public static class Store
{
    public static readonly string Dir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "ReFileBrowser");
    private static string BookmarksFile => Path.Combine(Dir, "bookmarks.txt");
    private static string HistoryFile => Path.Combine(Dir, "history.txt");
    private static string SettingsFile => Path.Combine(Dir, "settings.ini");
    private static string SessionFile => Path.Combine(Dir, "session.txt");

    private static System.Windows.Forms.Timer _flushTimer;
    private static bool _historyDirty;

    private static readonly string Profile360 = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData), "360FileBrowser", "Profile");

    public static List<Bookmark> Bookmarks = new();
    public static List<string> History = new();
    public static Dictionary<string, string> Settings = new(StringComparer.OrdinalIgnoreCase);

    public static event Action BookmarksChanged;

    public static void Load()
    {
        Directory.CreateDirectory(Dir);
        bool first = !File.Exists(SettingsFile);
        if (File.Exists(SettingsFile))
            foreach (var line in File.ReadAllLines(SettingsFile, Encoding.UTF8))
            {
                int i = line.IndexOf('=');
                if (i > 0) Settings[line[..i].Trim()] = line[(i + 1)..].Trim();
            }

        if (File.Exists(BookmarksFile))
            Bookmarks = File.ReadAllLines(BookmarksFile, Encoding.UTF8)
                .Select(l => l.Split('\t'))
                .Where(a => a.Length >= 2 && a[1].Length > 0)
                .Select(a => new Bookmark { Name = a[0], Path = a[1] }).ToList();
        else if (first)
            Bookmarks = Import360Bookmarks();

        if (File.Exists(HistoryFile))
            History = File.ReadAllLines(HistoryFile, Encoding.UTF8).Where(l => l.Length > 0).ToList();
        else if (first)
            History = Import360History();

        if (first)
        {
            Import360Window();
            SaveAll();
        }

        PaneSettings.NavPane = GetBool("NavPane", true);
        PaneSettings.PreviewPane = GetBool("PreviewPane", false);
        PaneSettings.DetailsPane = GetBool("DetailsPane", false);
        FolderViews.Load();
    }

    public static bool GetBool(string key, bool def) => Settings.TryGetValue(key, out var v) ? v == "1" : def;
    public static int GetInt(string key, int def) => Settings.TryGetValue(key, out var v) && int.TryParse(v, out var n) ? n : def;
    public static void Set(string key, object value) => Settings[key] = value is bool b ? (b ? "1" : "0") : value.ToString();

    public static void SaveSettings()
    {
        Set("NavPane", PaneSettings.NavPane);
        Set("PreviewPane", PaneSettings.PreviewPane);
        Set("DetailsPane", PaneSettings.DetailsPane);
        WriteSafe(SettingsFile, Settings.Select(kv => kv.Key + "=" + kv.Value));
    }

    public static void SaveBookmarks()
    {
        WriteSafe(BookmarksFile, Bookmarks.Select(b => b.Name.Replace('\t', ' ') + "\t" + b.Path));
        BookmarksChanged?.Invoke();
    }

    public static void SaveHistory() { _historyDirty = false; WriteSafe(HistoryFile, History.Take(30)); }

    public static void SaveAll() { SaveSettings(); SaveBookmarks(); SaveHistory(); }

    /// <summary>合并高频写盘（历史/视图），1 秒后统一落盘；关窗和退出时调 Flush() 立刻写入。</summary>
    internal static void ScheduleFlush()
    {
        if (_flushTimer == null)
        {
            _flushTimer = new System.Windows.Forms.Timer { Interval = 1000 };
            _flushTimer.Tick += (_, _) => Flush();
        }
        _flushTimer.Stop();
        _flushTimer.Start();
    }

    public static void Flush()
    {
        _flushTimer?.Stop();
        if (_historyDirty) SaveHistory();
        FolderViews.Flush();
    }

    public static void SaveSession(IEnumerable<string> paths)
    {
        var list = paths?.Where(p => !string.IsNullOrWhiteSpace(p)).Distinct(StringComparer.OrdinalIgnoreCase).Take(64).ToList();
        if (list == null || list.Count == 0) return;
        WriteSafe(SessionFile, list);
    }

    public static bool HasSavedSession() => File.Exists(SessionFile) && new FileInfo(SessionFile).Length > 0;

    public static List<string> LoadSession()
    {
        if (!File.Exists(SessionFile)) return new();
        try { return File.ReadAllLines(SessionFile, Encoding.UTF8).Where(l => !string.IsNullOrWhiteSpace(l)).ToList(); }
        catch (IOException) { return new(); }
    }

    public static void AddHistory(string path)
    {
        if (string.IsNullOrEmpty(path) || path.StartsWith("::")) return;
        History.RemoveAll(h => string.Equals(h.TrimEnd('\\'), path.TrimEnd('\\'), StringComparison.OrdinalIgnoreCase));
        History.Insert(0, path);
        if (History.Count > 30) History.RemoveRange(30, History.Count - 30);
        _historyDirty = true;
        ScheduleFlush();
    }

    private static void WriteSafe(string file, IEnumerable<string> lines)
    {
        try
        {
            Directory.CreateDirectory(Dir);
            string tmp = file + ".tmp";
            File.WriteAllLines(tmp, lines, new UTF8Encoding(false));
            File.Move(tmp, file, true);
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    // ---------- 360 导入 ----------

    private static Dictionary<string, string> Read360Ini(string file)
    {
        var map = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        string path = Path.Combine(Profile360, file);
        if (!File.Exists(path)) return map;
        Encoding.RegisterProvider(CodePagesEncodingProvider.Instance);
        byte[] bytes = File.ReadAllBytes(path);
        string text = bytes.Length >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE
            ? Encoding.Unicode.GetString(bytes, 2, bytes.Length - 2)
            : Encoding.GetEncoding(936).GetString(bytes);
        foreach (var raw in text.Split('\n'))
        {
            var line = raw.Trim('\r', ' ');
            int i = line.IndexOf('=');
            if (i > 0) map[line[..i]] = line[(i + 1)..];
        }
        return map;
    }

    public static List<Bookmark> Import360Bookmarks()
    {
        var ini = Read360Ini("favoriates.ini");
        var list = new List<Bookmark>();
        for (int i = 0; i < 200; i++)
        {
            if (!ini.TryGetValue($"item{i}_path", out var p)) break;
            ini.TryGetValue($"item{i}_name", out var n);
            list.Add(new Bookmark { Name = string.IsNullOrEmpty(n) ? Path.GetFileName(p.TrimEnd('\\')) : n, Path = p });
        }
        return list;
    }

    private static List<string> Import360History()
    {
        var ini = Read360Ini("addr_history.ini");
        var list = new List<string>();
        for (int i = 0; i < 200; i++)
        {
            if (!ini.TryGetValue($"path{i}", out var p)) break;
            if (p.Length > 0) list.Add(p);
        }
        return list;
    }

    private static void Import360Window()
    {
        using var key = Registry.CurrentUser.OpenSubKey(@"Software\360FileBrowser");
        if (key == null) return;
        if (key.GetValue("wnd_left") is int l && key.GetValue("wnd_top") is int t
            && key.GetValue("wnd_right") is int r && key.GetValue("wnd_bottom") is int b && r > l && b > t)
        {
            Set("WindowWidth", r - l);
            Set("WindowHeight", b - t);
        }
    }
}

/// <summary>
/// 每个文件夹的查看方式，自己存一份。系统那份会在打开时被默认详细信息盖掉。
/// 行格式：路径、模式、图标尺寸、排序、分组、分组方向，以 Tab 分隔。排序和分组空着表示不改。
/// </summary>
public static class FolderViews
{
    private static string FilePath => Path.Combine(Store.Dir, "views.txt");
    private static readonly Dictionary<string, BrowserHost.ViewState> Map = new(StringComparer.OrdinalIgnoreCase);
    private static bool _dirty;

    public static void Load()
    {
        Map.Clear();
        if (!File.Exists(FilePath)) return;
        foreach (var line in File.ReadAllLines(FilePath, Encoding.UTF8))
        {
            var a = line.Split('\t');
            if (a.Length < 3 || a[0].Length == 0) continue;
            if (!int.TryParse(a[1], out int mode) || !int.TryParse(a[2], out int size)) continue;
            try
            {
                var s = new BrowserHost.ViewState { Mode = mode, Size = size };
                if (a.Length > 3 && a[3].Length > 0) s.Sort = Convert.FromHexString(a[3]);
                if (a.Length > 4 && a[4].Length > 0) s.Group = Convert.FromHexString(a[4]);
                if (a.Length > 5 && int.TryParse(a[5], out int asc)) s.GroupAsc = asc;
                Map[a[0]] = s;
            }
            catch (FormatException) { }
        }
    }

    public static BrowserHost.ViewState Get(Pidl folder)
    {
        string key = KeyOf(folder);
        return key != null && Map.TryGetValue(key, out var s) ? s : null;
    }

    public static void Put(Pidl folder, BrowserHost.ViewState state)
    {
        string key = KeyOf(folder);
        if (key == null || state == null) return;
        Map[key] = state;
        _dirty = true;
        Store.ScheduleFlush();
    }

    internal static void Flush()
    {
        if (!_dirty) return;
        _dirty = false;
        try
        {
            Directory.CreateDirectory(Store.Dir);
            string tmp = FilePath + ".tmp";
            File.WriteAllLines(tmp, Map.Select(kv => string.Join('\t',
                kv.Key, kv.Value.Mode, kv.Value.Size,
                kv.Value.Sort == null ? "" : Convert.ToHexString(kv.Value.Sort),
                kv.Value.Group == null ? "" : Convert.ToHexString(kv.Value.Group),
                kv.Value.GroupAsc)), new UTF8Encoding(false));
            File.Move(tmp, FilePath, true);
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
    }

    private static string KeyOf(Pidl folder)
    {
        if (folder == null) return null;
        string path = folder.FileSystemPath;
        if (!string.IsNullOrEmpty(path))
        {
            if (path.Length > 3) path = path.TrimEnd('\\');
            return path;
        }
        string name = folder.ParsingName;
        return string.IsNullOrEmpty(name) ? null : name;
    }
}
