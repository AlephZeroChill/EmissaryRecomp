namespace BrawlRecompiled;

// Play\UserData\Config.toml, edited the way the runtime's WriteSetting does: line by line, inside the key's
// section, comments and unknown keys kept. Paths can hold anything ('#', quotes, any script), since dvd_root
// may name a disc image anywhere on the computer.
sealed class GameConfig
{
    readonly string path;
    readonly List<string> lines;

    public GameConfig(string path)
    {
        this.path = path;
        lines = File.Exists(path) ? File.ReadAllLines(path).ToList() : new List<string>();
    }

    // The line without its comment: a '#' outside quotes.
    static string Strip(string line)
    {
        char quote = '\0';
        for (int i = 0; i < line.Length; i++)
        {
            char c = line[i];
            if (quote != '\0') { if (c == '\\' && quote == '"') i++; else if (c == quote) quote = '\0'; }
            else if (c is '"' or '\'') quote = c;
            else if (c == '#') return line[..i].Trim();
        }
        return line.Trim();
    }

    (int start, int end) Section(string section)
    {
        int s = lines.FindIndex(l => Strip(l) == "[" + section + "]");
        if (s < 0) return (-1, -1);
        int e = lines.FindIndex(s + 1, l => Strip(l).StartsWith('['));
        return (s, e < 0 ? lines.Count : e);
    }

    int KeyLine(string section, string key)
    {
        var (s, e) = Section(section);
        for (int i = s + 1; s >= 0 && i < e; i++)
        {
            string t = Strip(lines[i]);
            if (t.StartsWith(key) && t[key.Length..].TrimStart().StartsWith('=')) return i;
        }
        return -1;
    }

    // The raw value with surrounding quotes removed, or null when the key is absent.
    public string? Get(string section, string key)
    {
        int i = KeyLine(section, key);
        if (i < 0) return null;
        string v = Strip(lines[i]);
        v = v[(v.IndexOf('=') + 1)..].Trim();
        if (v.Length >= 2 && v[0] == '\'' && v[^1] == '\'') return v[1..^1];  // literal string: no escapes
        if (v.Length < 2 || v[0] != '"' || v[^1] != '"') return v;
        var text = new System.Text.StringBuilder();
        for (int c = 1; c < v.Length - 1; c++)
        {
            if (v[c] != '\\' || c + 1 >= v.Length - 1) { text.Append(v[c]); continue; }
            char e = v[++c];
            if (e == 'u' && c + 4 < v.Length - 1 && int.TryParse(v.AsSpan(c + 1, 4), System.Globalization.NumberStyles.HexNumber, null, out int code))
            {
                text.Append((char)code);
                c += 4;
            }
            else text.Append(e switch { 'n' => '\n', 't' => '\t', 'r' => '\r', _ => e });
        }
        return text.ToString();
    }

    public void Set(string section, string key, string raw)
    {
        string line = key + " = " + raw;
        int i = KeyLine(section, key);
        if (i >= 0) { lines[i] = line; return; }
        var (s, e) = Section(section);
        if (s < 0)
        {
            if (lines.Count > 0 && lines[^1].Length > 0) lines.Add("");
            lines.Add("[" + section + "]");
            lines.Add(line);
            return;
        }
        while (e > s + 1 && lines[e - 1].Trim().Length == 0) e--;
        lines.Insert(e, line);
    }

    public void Remove(string section, string key)
    {
        int i = KeyLine(section, key);
        if (i >= 0) lines.RemoveAt(i);
    }

    // A Windows path in the literal form ('C:\Games\brawl.iso') when it has no apostrophe, else a basic string with
    // its backslashes and quotes escaped. Text is written as UTF-8, which is what the game reads.
    public void SetString(string section, string key, string value)
    {
        if (value.Contains('\\') && !value.Contains('\'') && !value.Any(char.IsControl)) { Set(section, key, "'" + value + "'"); return; }
        var text = new System.Text.StringBuilder("\"");
        foreach (char c in value)
            text.Append(c switch { '\\' => "\\\\", '"' => "\\\"", '\n' => "\\n", '\t' => "\\t", '\r' => "\\r", _ when char.IsControl(c) => $"\\u{(int)c:X4}", _ => c.ToString() });
        Set(section, key, text.Append('"').ToString());
    }

    public void Save()
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllLines(path, lines);
    }
}
