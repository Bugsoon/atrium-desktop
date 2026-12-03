using System.Text.Json.Nodes;

namespace Atrium.Settings;

internal sealed partial class CoreClient
{
    // Puts a desktop widget in the first free place ("clock", "medium"); null on success.
    public async Task<string?> AddWidgetAsync(string kind, string size)
    {
        var r = await RequestAsync(new JsonObject { ["op"] = "add-widget", ["kind"] = kind, ["size"] = size });
        if (r == null) return Loc.T("Atrium is not running");
        return r["op"]?.GetValue<string>() == "ok" ? null : r["message"]?.GetValue<string>() ?? "error";
    }

    public async Task<string?> OpenFileBoxStorageAsync()
    {
        var r = await RequestAsync(new JsonObject { ["op"] = "open-filebox-storage" });
        if (r == null) return Loc.T("Atrium is not running");
        return r["op"]?.GetValue<string>() == "ok" ? null : r["message"]?.GetValue<string>() ?? "error";
    }

    public async Task<string?> ReturnAllFileBoxFilesAsync()
    {
        var r = await RequestAsync(new JsonObject { ["op"] = "return-filebox-files" });
        if (r == null) return Loc.T("Atrium is not running");
        return r["op"]?.GetValue<string>() == "ok" ? null : r["message"]?.GetValue<string>() ?? "error";
    }
}
