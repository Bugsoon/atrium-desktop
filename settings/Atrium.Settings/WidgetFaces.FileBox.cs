using Microsoft.UI.Xaml.Controls;
using Windows.UI;

namespace Atrium.Settings;

internal static partial class WidgetFaces
{
    // Sample preview matching PaintFileBoxFace for Settings widget gallery cards.
    private static void PaintFileBox(Canvas c, string size, double w, double h, Pal p)
    {
        const double headerH = 38;
        Text(c, Loc.T("File Box"), Pad, 4, w - 58, headerH - 2, 13, p.Text, 2, 0, p);
        Glyph(c, "\uE718", w - 54, 7, w - 32, headerH - 7, 11.5, p.Sub);
        Glyph(c, "\uE712", w - 30, 7, w - 8, headerH - 7, 12, p.Sub);
        Line(c, Pad, headerH, w - Pad, headerH, A(p.Text, 0.10), 1);

        int cols = size == "small" ? 2 : 4;
        int rows = size == "large" ? 3 : 2;
        double gridL = Pad, gridT = headerH + 6, gridW = w - 2 * Pad, cellW = (gridW - (cols - 1) * 6) / cols;
        (string Glyph, string Label, Color Tint)[] sample =
        [
            ("\uE8B7", Loc.T("Documents"), p.Blue),
            ("\uE8A5", "Notes.txt", p.Sub),
            ("\uEB9F", Loc.T("Media"), p.Orange),
            ("\uE74E", Loc.T("Apps"), p.Green),
            ("\uE8B7", "Work", p.Blue),
            ("\uE8A5", "Plan.md", p.Sub),
            ("\uE8A5", "Deck.pdf", p.Red),
            ("\uE8B7", Loc.T("Folders"), p.Blue),
        ];

        for (int row = 0; row < rows; row++)
        {
            for (int col = 0; col < cols; col++)
            {
                int idx = row * cols + col;
                if (idx >= sample.Length) break;
                double x = gridL + col * (cellW + 6);
                double y = gridT + row * 56;
                if (idx == 0) Fill(c, x + 2, y + 2, x + cellW - 2, y + 54, 8, p.Face);
                double iconX = x + (cellW - 24) / 2;
                Glyph(c, sample[idx].Glyph, iconX, y + 6, iconX + 24, y + 30, 20, sample[idx].Tint);
                Text(c, sample[idx].Label, x + 2, y + 32, x + cellW - 2, y + 52, 10, p.Text, 0, 1, p);
            }
        }
    }
}
