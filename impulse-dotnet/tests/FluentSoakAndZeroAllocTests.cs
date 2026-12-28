using System;
using System.Diagnostics;
using System.IO;
using System.Threading.Tasks;
using ImpulseGraph;
using ImpulseGraph.Vm;
using Xunit;
using Xunit.Abstractions;

namespace ImpulseGraph.Tests;

public class FluentSoakAndZeroAllocTests
{
    private readonly ITestOutputHelper _output;

    public FluentSoakAndZeroAllocTests(ITestOutputHelper output) => _output = output;

    private static string BuildRichE2ESnapshot()
    {
        string path = Path.Combine(Path.GetTempPath(), $"impulse_dotnet_e2e_{Guid.NewGuid():N}.imps");
        using (var w = new SnapshotWriter(path, globalFeatures: 1UL))
        {
            // Domain 0: User (6 nodes) with INT32 "age": [18, 25, 30, 19, 42, 50]
            w.AddDomain(0, 3 /* INT32 */, "User");
            w.SetDomainNodeCount(0, 6);
            w.AddDomainAttributeInt32(0, "age", new[] { 18, 25, 30, 19, 42, 50 });

            // Domain 1: Item (4 nodes)
            w.AddDomain(1, 3 /* INT32 */, "Item");
            w.SetDomainNodeCount(1, 4);

            // Rel 0: FOLLOWS (User -> User): 0->1, 0->2, 1->3, 2->4, 4->5
            w.AddRelation(0, 0, 0 /* RAW */, 6, 5, 0UL,
                new uint[] { 0, 2, 3, 4, 4, 5, 5 },
                new uint[] { 1, 2, 3, 4, 5 });
            w.SetRelationName(0, "FOLLOWS");

            // Rel 1: BOUGHT (User -> Item): 0->0, 1->1, 2->2, 4->3
            w.AddRelation(0, 1, 0 /* RAW */, 6, 4, 0UL,
                new uint[] { 0, 1, 2, 3, 3, 4, 4 },
                new uint[] { 0, 1, 2, 3 });
            w.SetRelationName(1, "BOUGHT");

            // Rel 2: UNDIR (User -> User, SIMPLE_UNDIRECTED triangle {0,1,2})
            w.AddRelation(0, 0, 0 /* RAW */, 6, 6, 0x3800UL,
                new uint[] { 0, 2, 4, 6, 6, 6, 6 },
                new uint[] { 1, 2, 0, 2, 0, 1 });
            w.SetRelationName(2, "UNDIR");

            w.FinalizeSnapshot();
        }
        return path;
    }

    [Fact]
    public void TestFluentV11MultiDomainE2E()
    {
        string path = BuildRichE2ESnapshot();
        try
        {
            using var snap = new Snapshot(path);

            // 1. 2-hop FOLLOWS from User 0 => [3, 4]
            ulong[] hop2 = snap.Domain("User").Traverse(0UL).Out("FOLLOWS").Out("FOLLOWS").ToArray();
            Assert.Equal(new ulong[] { 3, 4 }, hop2);

            // 2. Transitive+ from User 0 filtered age > 21 => [1, 2, 4, 5]
            ulong[] adults = snap.Domain("User").Traverse(0UL)
                .OutTransitive("FOLLOWS")
                .Filter("age", ">", 21L)
                .ToArray();
            Assert.Equal(new ulong[] { 1, 2, 4, 5 }, adults);

            // 3. Cross-domain Kleisli chain: User(0) -[:FOLLOWS*]-> filter(age>=30) -[:BOUGHT]-> Item => [2, 3]
            ulong[] items = snap.Domain("User").Traverse(0UL)
                .OutTransitive("FOLLOWS", includeSeed: true)
                .Filter("age", ">=", 30L)
                .Out("BOUGHT")
                .ToArray();
            Assert.Equal(new ulong[] { 2, 3 }, items);

            // 4. Set algebra: (TraverseAll age >= 30) Exclude (4, 5) => count 1
            var all30 = snap.Domain("User").TraverseAll().Filter("age", ">=", 30L);
            var excl = snap.Domain("User").Traverse(4UL, 5UL);
            Assert.Equal(1UL, all30.Exclude(excl).Count());

            // 5. Union & Intersect
            var u1 = snap.Domain("User").Traverse(0UL, 1UL);
            var u2 = snap.Domain("User").Traverse(1UL, 2UL);
            Assert.Equal(new ulong[] { 1 }, u1.Intersect(u2).ToArray());
            Assert.Equal(3UL, u1.Union(u2).Count());
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }

    [Fact]
    public void TestZeroAllocHotPathExecution()
    {
        string path = BuildRichE2ESnapshot();
        try
        {
            using var snap = new Snapshot(path);
            byte[] impb = snap.Domain("User").Traverse(0UL).Out("FOLLOWS").Out("FOLLOWS").Compile(countOnly: true);
            using var ws = new VmWorkspace(256UL * 1024UL);

            // Warmup JIT & P/Invoke stubs
            for (int i = 0; i < 50; i++)
            {
                Assert.Equal(0u, ws.Execute(impb, snap));
            }

            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                uint st = ws.Execute(impb, snap);
                if (st != 0u) throw new InvalidOperationException($"status={st}");
            }
            long allocated = GC.GetAllocatedBytesForCurrentThread() - before;
            _output.WriteLine($"Hot-path 1000x VmWorkspace.Execute allocated: {allocated} B");
            Assert.Equal(0L, allocated);
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }

    [Fact]
    public void TestMemorySoakAndSafeHandleLifecycle()
    {
        string path = BuildRichE2ESnapshot();
        try
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            long memBefore = GC.GetTotalMemory(forceFullCollection: true);

            using var ws = new VmWorkspace(256UL * 1024UL);
            for (int i = 0; i < 500; i++)
            {
                using var snap = new Snapshot(path);
                byte[] impb = snap.Domain("User").Traverse(0UL).Out("FOLLOWS").Compile(countOnly: true);
                Assert.Equal(0u, ws.Execute(impb, snap));
            }

            GC.Collect();
            GC.WaitForPendingFinalizers();
            GC.Collect();
            long memAfter = GC.GetTotalMemory(forceFullCollection: true);
            long delta = memAfter - memBefore;
            _output.WriteLine($"Soak 500x open/compile/execute/dispose heap delta: {delta} B");
            Assert.True(delta < 4L * 1024L * 1024L, $"Excessive managed heap growth: {delta} B");
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }

    [Fact]
    public async Task TestConcurrentMultiThreadStress()
    {
        string path = BuildRichE2ESnapshot();
        try
        {
            using var snap = new Snapshot(path);
            byte[] impb = snap.Domain("User").Traverse(0UL).OutTransitive("FOLLOWS").Compile(countOnly: true);

            var tasks = new Task[8];
            for (int w = 0; w < tasks.Length; w++)
            {
                tasks[w] = Task.Run(() =>
                {
                    using var ws = new VmWorkspace(256UL * 1024UL);
                    for (int i = 0; i < 250; i++)
                    {
                        Assert.Equal(0u, ws.Execute(impb, snap));
                        ulong[] res = ws.OutputU64Array(0);
                        Assert.Single(res);
                        Assert.Equal(5UL, res[0]);
                    }
                });
            }
            await Task.WhenAll(tasks);
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }

    [Fact]
    public void TestEmpiricalMicroBenchmarks()
    {
        string path = BuildRichE2ESnapshot();
        try
        {
            using var snap = new Snapshot(path);
            using var ws = new VmWorkspace(256UL * 1024UL);

            void Bench(string label, byte[] impb, int iters)
            {
                for (int i = 0; i < 200; i++) ws.Execute(impb, snap);
                long alloc0 = GC.GetAllocatedBytesForCurrentThread();
                long t0 = Stopwatch.GetTimestamp();
                for (int i = 0; i < iters; i++)
                {
                    if (ws.Execute(impb, snap) != 0u) throw new InvalidOperationException("VM error");
                }
                TimeSpan elapsed = Stopwatch.GetElapsedTime(t0);
                long alloc = GC.GetAllocatedBytesForCurrentThread() - alloc0;
                double nsPerOp = elapsed.TotalNanoseconds / iters;
                _output.WriteLine($"[BENCH] {label}: {nsPerOp:F1} ns/op ({alloc} B / {iters} iters)");
                Assert.Equal(0L, alloc);
            }

            Bench("Fluent 2-Hop PreCompiled", snap.Domain("User").Traverse(0UL).Out("FOLLOWS").Out("FOLLOWS").Compile(countOnly: true), 20_000);
            Bench("ImpLog Transitive PreCompiled", snap.CompileImpLog(".seed(0)\nreach(X, Y) :- FOLLOWS(X, Y).\nreach(X, Z) :- reach(X, Y), FOLLOWS(Y, Z).\n?- reach(0, Y)."), 20_000);
            Bench("Kernel Triangles PreCompiled", snap.CompileImpK("r = triangles(\"UNDIR\")"), 20_000);
            Bench("Kernel BfsLevels PreCompiled", snap.CompileImpK("r = bfs_levels(\"FOLLOWS\", [0])"), 20_000);
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }
}
