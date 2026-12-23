// Copied into an isolated Unity 2022.3 project by BreadFrames. No user Editor code is loaded.
using System;
using System.IO;
using System.Collections.Generic;
using System.Linq;
using System.Text.RegularExpressions;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEditor;
using UnityEditor.Rendering;

public static class BreadUnityCompiler
{
    [Serializable] public class Input
    {
        public int index;
        public string asset, kernel, keywords;
    }

    [Serializable] public class Job
    {
        public Input[] inputs;
        public int[] lods;
        public string[] passes, keywords;
        public int variantLimit;
        public string api;
    }

    [Serializable] public class Output
    {
        public string version;
        public List<Record> records = new List<Record>();
    }

    [Serializable] public class Record
    {
        public int index, sub, lod, passIndex, passOrdinal;
        public string name, pass, keywords, file, error, warnings, kernel;
    }

    static readonly Output output = new Output();
    static Job job;
    static string folder;

    static Record Start(Input f)
    {
        var row = new Record { index = f.index, kernel = f.kernel, keywords = f.keywords ?? "" };
        output.records.Add(row);
        return row;
    }

    static string[] Words(string value)
    {
        return value.Split((char[])null, StringSplitOptions.RemoveEmptyEntries);
    }

    static IEnumerable<string> Variants(string source)
    {
        var seen = new HashSet<string>();
        var groups = new List<string[]>();
        var skipped = new HashSet<string>();
        string clean = Regex.Replace(source.Replace("\\\n", ""), @"(?s)/\*.*?\*/|//[^\r\n]*", " ");
        foreach(Match m in Regex.Matches(clean, @"(?m)^\s*#\s*pragma[ \t]+([^\r\n]+)"))
        {
            var fields = Words(m.Groups[1].Value);
            if(fields.Length < 2) continue;
            if(fields[0] == "skip_variants") skipped.UnionWith(fields.Skip(1));
            if(!Regex.IsMatch(fields[0], @"^(multi_compile|shader_feature)(_local)?(_vertex|_fragment|_hull|_domain|_geometry)?$"))
                continue;
            var choices = fields.Skip(1).Where(k => Regex.IsMatch(k, @"^[A-Za-z_]\w*$"))
                .Select(k => k.Trim('_').Length == 0 ? "" : k).Distinct().ToList();
            if(fields[0].StartsWith("shader_feature") && choices.Count == 1) choices.Insert(0, "");
            if(choices.Count > 0) groups.Add(choices.ToArray());
        }
        foreach(string value in job.keywords)
        {
            var keys = Words(value);
            string set = string.Join(" ", keys.Distinct().OrderBy(k => k, StringComparer.Ordinal));
            if(!keys.Any(skipped.Contains) && seen.Add(set)) yield return set;
        }
        if(job.variantLimit <= 1 || groups.Count == 0) yield break;
        var combinations = new List<string> { "" };
        foreach(var choices in groups)
        {
            combinations = (from prefix in combinations from key in choices
                            where !skipped.Contains(key)
                            select (prefix + " " + key).Trim()).Take(job.variantLimit).ToList();
        }
        foreach(string value in combinations)
        {
            var keys = Words(value);
            string set = string.Join(" ", keys.Distinct().OrderBy(k => k, StringComparer.Ordinal));
            if(seen.Add(set)) yield return set;
        }
    }

    static bool Selected(string name, int index)
    {
        return job.passes.Length == 0 || job.passes.Any(p => string.Equals(name, p,
            StringComparison.OrdinalIgnoreCase) || p == index.ToString());
    }

    static void Graphics(Input f)
    {
        Shader shader = AssetDatabase.LoadAssetAtPath<Shader>(f.asset);
        if(!shader) throw new Exception("Unity could not import " + f.asset);
        var data = ShaderUtil.GetShaderData(shader);
        var ordinals = new Dictionary<string, int>();
        var platform = job.api == "GLES3" ? ShaderCompilerPlatform.GLES3x : ShaderCompilerPlatform.Vulkan;
        for(int s = 0; s < data.SerializedSubshaderCount; ++s)
        {
            var sub = data.GetSerializedSubshader(s);
            int lod = sub.LevelOfDetail;
            if(job.lods.Length > 0 && !job.lods.Contains(lod)) continue;
            for(int p = 0; p < sub.PassCount; ++p)
            {
                var pass = sub.GetPass(p);
                if(pass.IsGrabPass) continue;
                string name = pass.Name;
                if(string.IsNullOrEmpty(name)) name = pass.FindTagValue(new ShaderTagId("LightMode")).name;
                if(string.IsNullOrEmpty(name)) name = "Pass " + p;
                int ordinal;
                string id = lod + "/" + name;
                ordinals.TryGetValue(id, out ordinal);
                ordinals[id] = ordinal + 1;
                if(!Selected(name, p)) continue;
                foreach(string keys in Variants(pass.SourceCode ?? ""))
                {
                    var r = Start(f);
                    r.name = shader.name;
                    r.sub = s;
                    r.lod = lod;
                    r.pass = name;
                    r.passIndex = p;
                    r.passOrdinal = ordinal;
                    r.keywords = keys;
                    try
                    {
                        // Both Android backends link the stages and return the program with Vertex.
                        var c = pass.CompileVariant(ShaderType.Vertex, Words(keys), platform, BuildTarget.Android);
                        string messages = string.Join("\n", c.Messages.Select(m => m.file + "(" + m.line + ") " + m.message));
                        if(!c.Success || c.ShaderData == null || c.ShaderData.Length == 0)
                            throw new Exception(messages.Length > 0 ? messages : "Unity produced no compiled program");
                        r.warnings = messages;
                        r.file = "pass-" + output.records.Count + ".bin";
                        File.WriteAllBytes(Path.Combine(folder, r.file), c.ShaderData);
                    }
                    catch(Exception ex) { r.error = ex.Message; }
                }
            }
        }
        if(!output.records.Any(r => r.index == f.index))
            throw new Exception("No matching pass or LOD. " + string.Join("\n",
                ShaderUtil.GetShaderMessages(shader).Select(m => m.message)));
    }

    static void Compute(List<Input> compute)
    {
        if(compute.Count == 0) return;
        PlayerSettings.SetUseDefaultGraphicsAPIs(BuildTarget.Android, false);
        PlayerSettings.SetGraphicsAPIs(BuildTarget.Android, new[]{ GraphicsDeviceType.Vulkan });
        string bake = Path.Combine(folder, "Bake");
        Directory.CreateDirectory(bake);
        var bundles = new List<AssetBundleBuild>();
        var rows = new List<Record>();
        foreach(var f in compute)
        {
            var row = Start(f);
            row.pass = row.kernel;
            row.file = "Bake/kernel-" + output.records.Count;
            var shader = AssetDatabase.LoadAssetAtPath<ComputeShader>(f.asset);
            if(!shader) { row.error = "Missing compute shader " + f.asset; continue; }
            row.name = shader.name;
            bundles.Add(new AssetBundleBuild { assetBundleName = Path.GetFileName(row.file),
                assetNames = new[] { f.asset } });
            rows.Add(row);
        }
        if(rows.Count == 0) return;
        var flags = BuildAssetBundleOptions.UncompressedAssetBundle | BuildAssetBundleOptions.ForceRebuildAssetBundle;
        var manifest = BuildPipeline.BuildAssetBundles(bake, bundles.ToArray(), flags, BuildTarget.Android);
        foreach(var row in rows)
            if(!manifest || !File.Exists(Path.Combine(folder, row.file)))
                row.error = "Android Vulkan compute build failed. See Unity.log.";
    }

    public static void Run()
    {
        string projectRoot = Path.GetDirectoryName(Application.dataPath);
        folder = Path.Combine(projectRoot, "Compiled");
        Directory.CreateDirectory(folder);
        job = JsonUtility.FromJson<Job>(File.ReadAllText(Path.Combine(projectRoot, "Job.json")));
        output.version = Application.unityVersion;
        var compute = new List<Input>();
        foreach(var f in job.inputs)
        {
            if(!string.IsNullOrEmpty(f.kernel)) { compute.Add(f); continue; }
            try { Graphics(f); }
            catch(Exception e) { Start(f).error = e.Message; }
        }
        try { Compute(compute); }
        catch(Exception e) { foreach(var f in compute) Start(f).error = e.Message; }
        File.WriteAllText(Path.Combine(folder, "index.json"), JsonUtility.ToJson(output, true));
    }
}
