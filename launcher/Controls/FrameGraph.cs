using System.Globalization;
using System.Windows;
using System.Windows.Documents;
using System.Windows.Input;
using System.Windows.Media;
using GlidepathManager.Services;

namespace GlidepathManager.Controls;

/// <summary>
/// Frame-time graph of one session: time along the bottom, milliseconds per frame up the side.
/// Each pixel column shows the slowest frame in it (line) over the average (filled), so a single
/// stutter is never averaged away. Shaded: loading pauses (gray) and stretches with the traversal
/// fix switched off (amber). Small marks on top: where the player pressed the marker key.
/// Hover shows the time and the slowest frame at that point.
/// </summary>
public class FrameGraph : FrameworkElement
{
    SessionData? _data;
    double[] _cum = Array.Empty<double>();   // seconds at the end of each frame
    double _stutterMs = 20;
    double? _hoverX;

    public void SetData(SessionData? data, double stutterMs)
    {
        _data = data;
        _stutterMs = stutterMs;
        _cum = new double[data?.Ms.Length ?? 0];
        double t = 0;
        for (int i = 0; i < _cum.Length; i++) { t += Math.Max(0, data!.Ms[i]) / 1000.0; _cum[i] = t; }
        InvalidateVisual();
    }

    protected override Size MeasureOverride(Size available) =>
        new(double.IsInfinity(available.Width) ? 600 : available.Width, 220);

    protected override void OnMouseMove(MouseEventArgs e) { _hoverX = e.GetPosition(this).X; InvalidateVisual(); }
    protected override void OnMouseLeave(MouseEventArgs e) { _hoverX = null; InvalidateVisual(); }

    // theme brushes can't always be frozen (they follow the theme), so build a plain copy
    static Brush Faded(Brush b, double opacity)
    {
        var c = b is SolidColorBrush s ? s.Color : Colors.Gray;
        var f = new SolidColorBrush(c) { Opacity = opacity };
        f.Freeze();
        return f;
    }

    Brush Res(string key, Color fallback) => TryFindResource(key) as Brush ?? new SolidColorBrush(fallback);

    protected override void OnRender(DrawingContext dc)
    {
        double w = ActualWidth, h = ActualHeight;
        dc.DrawRectangle(Brushes.Transparent, null, new Rect(0, 0, w, h));   // hit-testable for hover
        if (_data == null || _cum.Length < 2 || w < 120) return;

        var text = Res("TextFillColorSecondaryBrush", Colors.Gray);
        var grid = new Pen(Res("ControlStrokeColorDefaultBrush", Color.FromArgb(40, 128, 128, 128)), 1);
        var accent = Res("AccentFillColorDefaultBrush", Colors.DodgerBlue);
        var critical = Res("SystemFillColorCriticalBrush", Colors.IndianRed);
        var caution = Res("SystemFillColorCautionBrush", Colors.Goldenrod);
        double dpi = VisualTreeHelper.GetDpi(this).PixelsPerDip;
        var face = new Typeface(TextElement.GetFontFamily(this), FontStyles.Normal, FontWeights.Normal, FontStretches.Normal);
        FormattedText Txt(string s) => new(s, CultureInfo.CurrentCulture, FlowDirection.LeftToRight, face, 11, text, dpi);

        const double left = 46, bottom = 22, top = 8, right = 8;
        double pw = w - left - right, ph = h - top - bottom;
        double total = _cum[^1];
        if (total <= 0) return;

        // y scale: room for the slowest gameplay frame (so a stutter's size shows), at least 33 ms, at most 200 ms
        double worst = 0;
        for (int i = 1; i < _data.Ms.Length; i++) if (_data.Ms[i] < 250 && _data.Ms[i] > worst) worst = _data.Ms[i];   // [0] includes startup; 250 ms+ is loading, drawn clipped
        double yMax = new[] { 33.4, 50, 100, 200 }.FirstOrDefault(v => v >= worst * 1.05, 200);
        double Y(double ms) => top + ph - Math.Min(ms, yMax) / yMax * ph;
        double X(double sec) => left + sec / total * pw;

        // columns
        int cols = (int)pw;
        var colMax = new double[cols]; var colAvg = new double[cols];
        var colOff = new bool[cols]; var colPause = new bool[cols]; var colMark = new bool[cols];
        var colN = new int[cols];
        for (int i = 0; i < _cum.Length; i++)
        {
            int c = Math.Min(cols - 1, (int)((_cum[i] - _data.Ms[i] / 2000.0) / total * cols));
            if (c < 0) c = 0;
            float m = _data.Ms[i];
            if (m >= SessionService.PauseMs) { int c1 = Math.Min(cols - 1, (int)(_cum[i] / total * cols)); for (int k = Math.Max(0, (int)((_cum[i] - m / 1000.0) / total * cols)); k <= c1; k++) colPause[k] = true; continue; }
            if (m > colMax[c]) colMax[c] = m;
            colAvg[c] += m; colN[c]++;
            if ((_data.Flags[i] & 1) == 0) colOff[c] = true;
            if ((_data.Flags[i] & 2) != 0) colMark[c] = true;
        }
        for (int c = 0; c < cols; c++) if (colN[c] > 0) colAvg[c] /= colN[c];

        // shading: fix off (amber), loading pauses (gray)
        var offBrush = Faded(caution, 0.16);
        var pauseBrush = Faded(text, 0.12);
        for (int c = 0; c < cols; c++)
        {
            if (colPause[c]) dc.DrawRectangle(pauseBrush, null, new Rect(left + c, top, 1, ph));
            else if (colOff[c]) dc.DrawRectangle(offBrush, null, new Rect(left + c, top, 1, ph));
        }

        // grid lines and labels
        foreach (double ms in new[] { 0, 8.3, 16.7, 33.3, 50, 100, 200 }.Where(v => v <= yMax))
        {
            double y = Y(ms);
            dc.DrawLine(grid, new Point(left, y), new Point(left + pw, y));
            var ft = Txt(ms == 0 ? "0" : $"{ms:0.#} ms");
            dc.DrawText(ft, new Point(left - ft.Width - 6, y - ft.Height / 2));
        }
        double stepMin = new[] { 0.5, 1, 2, 5, 10, 15, 30, 60 }.FirstOrDefault(s => total / 60.0 / s <= 8, 60);
        for (double m = 0; m <= total / 60.0 + 1e-9; m += stepMin)
        {
            double x = X(m * 60);
            var ft = Txt(m == 0 ? "0" : Loc.F("{0} min", $"{m:0.#}"));
            dc.DrawText(ft, new Point(Math.Min(x - ft.Width / 2, w - ft.Width), top + ph + 4));
        }

        // stutter limit
        var limitPen = new Pen(critical, 1) { DashStyle = DashStyles.Dash };
        if (_stutterMs < yMax) dc.DrawLine(limitPen, new Point(left, Y(_stutterMs)), new Point(left + pw, Y(_stutterMs)));

        // average (filled) and slowest-frame line
        var avgFill = Faded(accent, 0.35);
        var area = new StreamGeometry();
        using (var g = area.Open())
        {
            g.BeginFigure(new Point(left, Y(0)), true, true);
            for (int c = 0; c < cols; c++) if (colN[c] > 0) g.LineTo(new Point(left + c, Y(colAvg[c])), false, false);
            g.LineTo(new Point(left + pw, Y(0)), false, false);
        }
        area.Freeze();
        dc.DrawGeometry(avgFill, null, area);
        var line = new StreamGeometry();
        using (var g = line.Open())
        {
            bool started = false;
            for (int c = 0; c < cols; c++)
            {
                if (colN[c] == 0) { started = false; continue; }
                var p = new Point(left + c + 0.5, Y(colMax[c]));
                if (!started) { g.BeginFigure(p, false, false); started = true; } else g.LineTo(p, true, false);
            }
        }
        line.Freeze();
        dc.DrawGeometry(null, new Pen(accent, 1.2), line);
        // stutters stand out
        var dot = new Pen(critical, 2);
        for (int c = 0; c < cols; c++)
            if (colMax[c] >= _stutterMs) dc.DrawLine(dot, new Point(left + c + 0.5, Y(colMax[c])), new Point(left + c + 0.5, Y(colMax[c]) + 3));
        for (int c = 0; c < cols; c++)
            if (colMark[c]) dc.DrawGeometry(text, null, new PathGeometry(new[] { new PathFigure(new Point(left + c, top), new[] { new PolyLineSegment(new[] { new Point(left + c - 4, top - 6), new Point(left + c + 4, top - 6) }, true) }, true) }));

        // hover read-out
        if (_hoverX is double hx && hx >= left && hx < left + pw)
        {
            int c = (int)(hx - left);
            dc.DrawLine(new Pen(text, 1), new Point(hx, top), new Point(hx, top + ph));
            double sec = (hx - left) / pw * total;
            string s = colPause[c] ? $"{(int)(sec / 60)}:{sec % 60:00} · loading"
                     : colN[c] == 0 ? $"{(int)(sec / 60)}:{sec % 60:00}"
                     : $"{(int)(sec / 60)}:{sec % 60:00} · slowest {colMax[c]:F1} ms · average {colAvg[c]:F1} ms ({1000 / colAvg[c]:F0} fps){(colOff[c] ? " · fix off" : "")}";
            var ft = Txt(s);
            double tx = Math.Min(hx + 8, w - ft.Width - 4);
            var bg = TryFindResource("SolidBackgroundFillColorBaseBrush") as Brush ?? Brushes.Black;
            dc.DrawRectangle(bg, null, new Rect(tx - 4, top, ft.Width + 8, ft.Height + 4));
            dc.DrawText(ft, new Point(tx, top + 2));
        }
    }
}
