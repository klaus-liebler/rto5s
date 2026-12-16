// SPDX-License-Identifier: MIT
using System.Reflection;
using System.Reflection.Emit;

namespace FirmwareBuilder.Common;

// Ermittelt VOR dem Start eines Build-Schritts, welche Pflicht-Argumente er braucht -- damit eine lange
// Pipeline nicht erst nach Minuten (Host-Tests, ...) an einem fehlenden "--model" scheitert.
//
// Keine zweite Deklaration, die mit dem Code auseinanderlaufen koennte: der IL-Code des Schritts wird
// nach dem Muster  ldstr "--flag"; call Cli.GetRequiredArgValue  durchsucht, und zwar rekursiv durch
// alle aufgerufenen bzw. per Delegat referenzierten Methoden (Hilfsmethoden, Lambdas, lokale
// Funktionen, per BuildStepRunner.Invoke(ctx, Schritt) aufgerufene Unterschritte) aus den Assemblies
// der Schritt-Container. Annahme: Pflicht-Argumente werden mit einem String-Literal als Flag gelesen
// und unbedingt gebraucht (ein nur in einem Zweig gelesenes Pflicht-Argument wuerde vorab verlangt).
public static class RequiredArgsAnalyzer
{
    private static readonly MethodInfo getRequiredArgValue =
        typeof(Cli).GetMethod(nameof(Cli.GetRequiredArgValue))!;

    private static readonly Dictionary<short, OpCode> opCodes = typeof(OpCodes)
        .GetFields(BindingFlags.Public | BindingFlags.Static)
        .Select(f => (OpCode)f.GetValue(null)!)
        .ToDictionary(o => o.Value);

    public static IReadOnlyCollection<string> RequiredFlags(MethodInfo step, IEnumerable<Assembly> scanAssemblies)
    {
        var assemblies = scanAssemblies.ToHashSet();
        var flags = new SortedSet<string>(StringComparer.Ordinal);
        var visited = new HashSet<MethodBase>();
        var todo = new Stack<MethodBase>();
        todo.Push(step);
        while (todo.Count > 0)
        {
            var method = todo.Pop();
            if (!visited.Add(method)) continue;
            foreach (var callee in Scan(method, flags))
            {
                if (assemblies.Contains(callee.Module.Assembly) && !visited.Contains(callee))
                {
                    todo.Push(callee);
                }
            }
        }
        return flags;
    }

    private static IEnumerable<MethodBase> Scan(MethodBase method, SortedSet<string> flags)
    {
        byte[]? il;
        try
        {
            il = method.GetMethodBody()?.GetILAsByteArray();
        }
        catch (Exception)
        {
            il = null;
        }
        if (il is null) yield break;

        var module = method.Module;
        var typeArgs = method.DeclaringType is { IsGenericType: true } t ? t.GetGenericArguments() : null;
        var methodArgs = method.IsGenericMethod ? method.GetGenericArguments() : null;
        string? lastString = null;
        int pos = 0;
        while (pos < il.Length)
        {
            short code = il[pos++];
            if (code == 0xFE && pos < il.Length)
            {
                code = (short)(0xFE00 | il[pos++]);
            }
            if (!opCodes.TryGetValue(code, out var op)) yield break; // unbekannter Opcode: Rest ueberspringen

            int operandSize = op.OperandType switch
            {
                OperandType.InlineNone => 0,
                OperandType.ShortInlineBrTarget or OperandType.ShortInlineI or OperandType.ShortInlineVar => 1,
                OperandType.InlineVar => 2,
                OperandType.InlineI8 or OperandType.InlineR => 8,
                OperandType.InlineSwitch => 4 + 4 * BitConverter.ToInt32(il, pos),
                _ => 4,
            };

            string? currentString = null;
            if (op.OperandType == OperandType.InlineString)
            {
                try
                {
                    currentString = module.ResolveString(BitConverter.ToInt32(il, pos));
                }
                catch (Exception)
                {
                    // nicht aufloesbar -- ignorieren
                }
            }
            else if (op.OperandType == OperandType.InlineMethod)
            {
                MethodBase? callee = null;
                try
                {
                    callee = module.ResolveMethod(BitConverter.ToInt32(il, pos), typeArgs, methodArgs);
                }
                catch (Exception)
                {
                    // z.B. generische Instanziierung nicht aufloesbar -- ignorieren
                }
                if (callee is MethodInfo mi && mi == getRequiredArgValue)
                {
                    if (lastString is not null) flags.Add(lastString);
                }
                else if (callee is not null)
                {
                    yield return callee;
                }
            }

            lastString = currentString;
            pos += operandSize;
        }
    }
}
