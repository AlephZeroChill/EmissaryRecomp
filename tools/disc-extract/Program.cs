using BrawlRecompiled;

try
{
    // --only <path>...: just these files, or the files under these folders ("sys/main.dol", "files/module/"): what
    // the build translates, when the game itself is played from the image.
    int only = Array.IndexOf(args, "--only");
    var prefixes = only >= 0 ? args[(only + 1)..] : Array.Empty<string>();
    if ((only < 0 ? args.Length : only) != 2 || (only >= 0 && prefixes.Length == 0))
        throw new ArgumentException("Usage: DiscExtract IMAGE OUTPUT_DIRECTORY [--only PATH...]");
    using var disc = WiiDisc.Open(args[0]);
    if (disc.GameId != WiiDisc.Game)
        throw new InvalidDataException(disc.Problem());
    // Build compatibility is checked against the prelinked DOL hash before translation;
    // the retail revision byte alone does not identify the executable's contents.
    Console.WriteLine($"Extracting {disc.GameId}, revision {disc.Revision}: {disc.Title}");
    Func<string, bool>? include = only < 0 ? null
        : path => prefixes.Any(p => p.EndsWith('/') ? path.StartsWith(p, StringComparison.Ordinal) : path == p);
    int written = disc.Extract(args[1], (done, total, path) =>
    {
        if (done % 100 == 0 || done == total) Console.WriteLine($"{done}/{total}: {path}");
    }, default, include);
    if (disc.Holes > 0) throw new InvalidDataException("The image is incomplete (blocks missing); dump the disc again.");
    if (written == 0) throw new InvalidDataException("Nothing on the disc matched --only.");
    return 0;
}
catch (Exception error)
{
    Console.Error.WriteLine(error.Message);
    return 1;
}
