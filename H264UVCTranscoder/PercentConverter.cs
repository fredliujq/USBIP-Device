using System.Globalization;
using System.Windows.Data;

namespace H264UVCTranscoder;

/// <summary>0..1 进度 → 0..100，供 ProgressBar 显示。</summary>
public sealed class PercentConverter : IValueConverter
{
    public object Convert(object value, Type targetType, object parameter, CultureInfo culture)
        => value is double d ? Math.Clamp(d * 100, 0, 100) : 0d;

    public object ConvertBack(object value, Type targetType, object parameter, CultureInfo culture)
        => Binding.DoNothing;
}