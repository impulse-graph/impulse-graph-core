using System;
using System.IO;
using ImpulseGraph;
using ImpulseGraph.Vm;
using Xunit;

namespace ImpulseGraph.Tests;

public class GraphKernelsAndDslTests
{
    private static string BuildTier2Snapshot()
    {
        string path = Path.Combine(Path.GetTempPath(), $"impulse_dotnet_tier2_{Guid.NewGuid():N}.imps");
        using (var w = new SnapshotWriter(path, globalFeatures: 1UL))
        {
            w.AddDomain(0, 3 /* INT32 */, "Node");
            w.SetDomainNodeCount(0, 4);

            // Relation 0: NEXT (0 -> 1 -> 2 -> 3)
            w.AddRelation(0, 0, 0 /* RAW */, 4, 3, 0UL,
                new uint[] { 0, 1, 2, 3, 3 },
                new uint[] { 1, 2, 3 });
            w.SetRelationName(0, "NEXT");

            // Relation 1: UNDIR (triangle {0,1,2} + isolated 3; SIMPLE_UNDIRECTED = 0x3800)
            w.AddRelation(0, 0, 0 /* RAW */, 4, 6, 0x3800UL,
                new uint[] { 0, 2, 4, 6, 6 },
                new uint[] { 1, 2, 0, 2, 0, 1 });
            w.SetRelationName(1, "UNDIR");

            w.SetMetadata("tier", "tier2-dotnet");
            w.FinalizeSnapshot();
        }
        return path;
    }

    [Fact]
    public void TestWriterKernelsAndDslParity()
    {
        string path = BuildTier2Snapshot();
        try
        {
            using var snap = new Snapshot(path);
            Assert.Equal("tier2-dotnet", snap.GetMetadata("tier"));
            Assert.Equal(2, snap.RelationCount);

            var k = snap.Kernels();
            Assert.Equal(1UL, k.Triangles("UNDIR"));

            var cc = k.CC("UNDIR");
            Assert.Equal(4, cc.Length);
            Assert.Equal(cc[0], cc[1]);
            Assert.Equal(cc[1], cc[2]);
            Assert.NotEqual(cc[2], cc[3]);

            var levels = k.BfsLevels("NEXT", new ulong[] { 0 });
            Assert.Equal(new long[] { 0, 1, 2, 3 }, levels);

            var topo = k.TopoSort("NEXT");
            Assert.Equal(4, topo.Length);

            var pr = k.PageRankPull("UNDIR", 0.85, 10);
            Assert.Equal(4, pr.Length);
            Assert.True(pr[0] > 0.0);

            using (var logWs = snap.ImpLog(".seed(0)\nreach(X, Y) :- NEXT(X, Y).\nreach(X, Z) :- reach(X, Y), NEXT(Y, Z).\n?- reach(0, Y)."))
            {
                var reached = logWs.OutputU64Array(0);
                Assert.Equal(3, reached.Length);
            }

            using (var scmWs = snap.ImpScm("(query (let ((s (seed \"Node\" 0))) (collect :frontier-ids \"out\" (walk :fwd \"NEXT\" s :transitive+))))"))
            {
                var reached = scmWs.OutputU64Array(0);
                Assert.Equal(3, reached.Length);
            }

            using (var kWs = snap.ImpK("d = bfs_levels(\"NEXT\", [0])"))
            {
                var kLevels = kWs.OutputI64Array(0);
                Assert.Equal(new long[] { 0, 1, 2, 3 }, kLevels);
            }

            Assert.Throws<InvalidOperationException>(() => snap.CompileImpScm("(invalid"));
            Assert.Throws<InvalidOperationException>(() => snap.CompileImpLog("not valid datalog"));
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }
}
