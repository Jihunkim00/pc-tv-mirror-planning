using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

namespace PcTvMirror.Performance
{
    public sealed class EmulatorTestProcess : IDisposable
    {
        private readonly SafeFileHandle job;
        private readonly Process launcher;
        private readonly Task<LogSummary> stdout;
        private readonly Task<LogSummary> stderr;

        public int LauncherId { get; private set; }
        public bool HasExited { get { return launcher.HasExited; } }
        public int ExitCode { get { return launcher.ExitCode; } }

        public EmulatorTestProcess(ProcessStartInfo start, string directory, long bytesPerStream)
        {
            if (bytesPerStream < 4)
                throw new ArgumentOutOfRangeException("bytesPerStream", "The output budget must allow the initial log and both recent files.");
            job = Native.CreateJobObject(IntPtr.Zero, null);
            if (job.IsInvalid) throw new System.ComponentModel.Win32Exception();
            launcher = new Process { StartInfo = start };
            try
            {
                var limits = new Native.ExtendedLimits();
                limits.Basic.LimitFlags = 0x2000; // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
                if (!Native.SetInformationJobObject(job, 9, ref limits, Marshal.SizeOf(limits)))
                    throw new System.ComponentModel.Win32Exception();
                launcher.Start();
                LauncherId = launcher.Id;
                // The launcher waits on stdin, so it cannot create an unowned emulator.
                if (!Native.AssignProcessToJobObject(job, launcher.Handle))
                    throw new System.ComponentModel.Win32Exception();
                stdout = Capture(launcher.StandardOutput.BaseStream, directory, "emulator.stdout", bytesPerStream);
                stderr = Capture(launcher.StandardError.BaseStream, directory, "emulator.stderr", bytesPerStream);
                CheckWriters();
                launcher.StandardInput.WriteLine("start");
                launcher.StandardInput.Close();
            }
            catch
            {
                job.Dispose();
                if (LauncherId != 0 && !launcher.HasExited) launcher.StandardInput.Close();
                launcher.Dispose();
                throw;
            }
        }

        public void CheckWriters()
        {
            if (stdout.IsFaulted) stdout.GetAwaiter().GetResult();
            if (stderr.IsFaulted) stderr.GetAwaiter().GetResult();
        }

        public long[] ProcessIds()
        {
            const int size = 4096;
            var buffer = Marshal.AllocHGlobal(size);
            try
            {
                if (!Native.QueryInformationJobObject(job, 3, buffer, size, IntPtr.Zero))
                    throw new System.ComponentModel.Win32Exception();
                int count = Marshal.ReadInt32(buffer, 4);
                return Enumerable.Range(0, count).Select(i => Marshal.ReadIntPtr(buffer, 8 + i * IntPtr.Size).ToInt64()).ToArray();
            }
            finally { Marshal.FreeHGlobal(buffer); }
        }

        public LogSummary[] Stop()
        {
            job.Dispose();
            if (!launcher.WaitForExit(5000)) throw new TimeoutException("Emulator launcher did not exit after closing its job.");
            if (!Task.WaitAll(new Task[] { stdout, stderr }, 5000))
                throw new TimeoutException("Emulator output writers did not drain after closing the job.");
            return new[] { stdout.Result, stderr.Result };
        }

        public void Dispose()
        {
            job.Dispose();
            launcher.Dispose();
        }

        public sealed class LogSummary
        {
            public string Stream { get; set; }
            public long ReceivedBytes { get; set; }
            public long RetainedBytes { get; set; }
            public long DiscardedBytes { get; set; }
            public long Rotations { get; set; }
            public string[] FilesInReadOrder { get; set; }
        }

        private static async Task<LogSummary> Capture(Stream input, string directory, string name, long budget)
        {
            var initial = Path.Combine(directory, name + ".initial.log");
            var recent = new[] {
                Path.Combine(directory, name + ".recent.0.log"),
                Path.Combine(directory, name + ".recent.1.log")
            };
            long recentBudget = budget / 4;
            long initialBudget = budget - 2 * recentBudget;
            var buffer = new byte[64 * 1024];
            long received = 0;
            long rotations = 0;
            int slot = 0;
            FileStream file = File.Open(initial, FileMode.CreateNew, FileAccess.Write, FileShare.Read);
            try
            {
                int size;
                while ((size = await input.ReadAsync(buffer, 0, buffer.Length).ConfigureAwait(false)) != 0)
                {
                    received += size;
                    int offset = 0;
                    while (offset < size)
                    {
                        long limit = rotations == 0 ? initialBudget : recentBudget;
                        if (file.Position == limit)
                        {
                            file.Dispose();
                            slot = (int)(rotations % 2);
                            file = File.Open(recent[slot], rotations < 2 ? FileMode.CreateNew : FileMode.Create,
                                FileAccess.Write, FileShare.Read);
                            rotations++;
                            limit = recentBudget;
                        }
                        int count = (int)Math.Min(size - offset, limit - file.Position);
                        file.Write(buffer, offset, count);
                        offset += count;
                    }
                }
            }
            finally { file.Dispose(); }
            var files = new[] { initial, recent[1 - slot], recent[slot] }.Where(File.Exists).ToArray();
            long retained = files.Sum(path => new FileInfo(path).Length);
            return new LogSummary {
                Stream = name, ReceivedBytes = received, RetainedBytes = retained, DiscardedBytes = received - retained,
                Rotations = Math.Max(0, rotations - 1), FilesInReadOrder = files
            };
        }

        private static class Native
        {
            [StructLayout(LayoutKind.Sequential)]
            public struct BasicLimits
            {
                public long PerProcessUserTimeLimit, PerJobUserTimeLimit;
                public uint LimitFlags;
                public UIntPtr MinimumWorkingSetSize, MaximumWorkingSetSize;
                public uint ActiveProcessLimit;
                public UIntPtr Affinity;
                public uint PriorityClass, SchedulingClass;
            }

            [StructLayout(LayoutKind.Sequential)]
            public struct ExtendedLimits
            {
                public BasicLimits Basic;
                public ulong ReadOps, WriteOps, OtherOps, ReadBytes, WriteBytes, OtherBytes;
                public UIntPtr ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
            }

            [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
            public static extern SafeFileHandle CreateJobObject(IntPtr attributes, string name);
            [DllImport("kernel32.dll", SetLastError = true)]
            public static extern bool SetInformationJobObject(SafeFileHandle job, int informationClass, ref ExtendedLimits limits, int size);
            [DllImport("kernel32.dll", SetLastError = true)]
            public static extern bool AssignProcessToJobObject(SafeFileHandle job, IntPtr process);
            [DllImport("kernel32.dll", SetLastError = true)]
            public static extern bool QueryInformationJobObject(SafeFileHandle job, int informationClass, IntPtr info, int size, IntPtr returned);
        }
    }
}
