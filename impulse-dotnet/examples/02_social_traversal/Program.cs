using System;
using System.Diagnostics;
using System.IO;
using ImpulseGraph;

namespace Examples;

class Program
{
    static void Main(string[] args)
    {
        Console.WriteLine("===============================================================");
        Console.WriteLine(" Impulse Graph Engine — Example 02: Social Graph Traversal (.NET)");
        Console.WriteLine("===============================================================\n");

        string path = Path.Combine(Path.GetTempPath(), "impulse_example_02_social.imps");
        using (var w = new SnapshotWriter(path, globalFeatures: 1UL))
        {
            w.AddDomain(0, 4 /* INT64 */, "User");
            w.SetDomainNodeCount(0, 8);
            w.AddRelation(0, 0, 0 /* RAW */, 8, 11, 0UL,
                new uint[] { 0, 2, 4, 6, 8, 9, 10, 11, 11 },
                new uint[] { 1, 2, 2, 3, 3, 4, 4, 5, 6, 7, 0 });
            w.SetRelationName(0, "FOLLOWS");
            w.FinalizeSnapshot();
        }

        try
        {
            using var snap = new Snapshot(path);
            var sw = Stopwatch.StartNew();
            ulong[] hop2 = snap.Domain("User")
                .Traverse(0UL)
                .Out("FOLLOWS")
                .Out("FOLLOWS")
                .ToArray();
            sw.Stop();

            Console.WriteLine($"2-Hop Friends-of-Friends from User 0: [{string.Join(", ", hop2)}] ({sw.Elapsed.TotalMicroseconds:F1} µs)");
            Console.WriteLine($"Total reachable via FOLLOWS+: {snap.Domain("User").Traverse(0UL).OutTransitive("FOLLOWS").Count()}");
        }
        finally
        {
            if (File.Exists(path)) File.Delete(path);
        }
    }
}
