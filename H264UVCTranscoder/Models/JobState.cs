namespace H264UVCTranscoder.Models;

public enum JobState
{
    Pending,    // 排队中
    Running,    // 转码中
    Done,       // 成功
    Failed,     // 失败
    Cancelled,  // 已取消
    Skipped     // 已可直通，无需转换
}

public static class JobStateExtensions
{
    public static string DisplayName(this JobState s) => s switch
    {
        JobState.Pending   => "排队中",
        JobState.Running   => "转码中",
        JobState.Done      => "成功",
        JobState.Failed    => "失败",
        JobState.Cancelled => "已取消",
        JobState.Skipped   => "可直通",
        _                  => ""
    };
}