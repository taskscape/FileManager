namespace FileManager.UiTests.Infrastructure;

internal static class ConfigurationSaveStatus
{
    private const int SharingViolation = unchecked((int)0x80070020);

    public static string MarkerPath => Path.Combine(UiTestSettings.TestDataRoot, ".config-save-status");

    public static bool IsComplete()
    {
        try
        {
            // The marker becomes visible before the native saver closes its write handle.
            using var stream = new FileStream(MarkerPath, FileMode.Open, FileAccess.Read,
                                              FileShare.ReadWrite | FileShare.Delete);
            using var reader = new StreamReader(stream);
            return reader.ReadToEnd() == "complete";
        }
        catch (FileNotFoundException)
        {
            return false;
        }
        catch (IOException exception) when (exception.HResult == SharingViolation)
        {
            return false;
        }
    }
}
