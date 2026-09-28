using H264UVCTranscoder.Models;

namespace H264UVCTranscoder.Core;

/// <summary>多文件并发转码调度器：控制并行度、汇总总体进度。</summary>
public sealed class ConversionRunner
{
    private readonly FfmpegCliEngine _engine;
    private readonly int _concurrency;

    public ConversionRunner(FfmpegCliEngine engine, int concurrency)
    {
        _engine = engine;
        _concurrency = Math.Max(1, concurrency);
    }

    /// <summary>
    /// 并行转码一组任务。onAllProgress 在每次任务完成/更新时回调总体进度。
    /// </summary>
    public async Task RunAllAsync(
        IReadOnlyList<TranscodeJob> jobs,
        TranscodeOptions options,
        Action<TranscodeJob, TranscodeProgress> onJobProgress,
        Action onTaskCompleted,
        CancellationToken ct)
    {
        using var sem = new SemaphoreSlim(_concurrency, _concurrency);

        var tasks = jobs.Select(j => Task.Run(async () =>
        {
            await sem.WaitAsync(ct);
            try
            {
                if (ct.IsCancellationRequested) { j.State = JobState.Cancelled; return; }
                j.State = JobState.Running;
                var tProgress = new Progress<TranscodeProgress>(p => onJobProgress(j, p));
                var sw = System.Diagnostics.Stopwatch.StartNew();
                bool ok = await _engine.TranscodeAsync(j, options, tProgress, ct);
                sw.Stop();
                j.Elapsed = sw.Elapsed.ToString(@"hh\:mm\:ss\.f");
                if (ct.IsCancellationRequested) j.State = JobState.Cancelled;
                else j.State = ok ? JobState.Done : JobState.Failed;
            }
            catch (OperationCanceledException)
            {
                j.State = JobState.Cancelled;
            }
            catch (Exception ex)
            {
                j.State = JobState.Failed;
                j.Error = ex.Message;
            }
            finally
            {
                if (j.Progress <= 0 && j.State == JobState.Done) j.Progress = 1.0;
                onTaskCompleted();
                sem.Release();
            }
        }, ct));

        // periodic overall-progress reporting
        using var overallTimer = new System.Threading.PeriodicTimer(TimeSpan.FromMilliseconds(200));
        var overallTask = Task.Run(async () =>
        {
            try
            {
                while (await overallTimer.WaitForNextTickAsync(ct))
                {
                    if (!jobs.Any(j => j.State == JobState.Pending || j.State == JobState.Running)) break;
                    onTaskCompleted(); // 触发 UI 汇总刷新
                }
            }
            catch (OperationCanceledException) { }
        }, ct);

        await Task.WhenAll(tasks);
        try { overallTimer.Dispose(); } catch { }
        onTaskCompleted();
    }
}