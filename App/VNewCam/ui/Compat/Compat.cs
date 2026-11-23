// ============================ net48 / VS2019 兼容层 ============================
// 本工程目标框架 net48（VS2019 可编译、Win7 可运行），语言级别 C# 9。
// 这里放 net48 编译所需的 polyfill：
//   IsExternalInit —— C# 9 的 init 访问器 / record 需要它，.NET 5 起才内建；
// 另注：字符串的 Range 切片（s[..n]）在 net48 上需要 Index/Range 类型，
// 这里一律改写为 Substring，不引入额外 polyfill。

#if !NET5_0_OR_GREATER
namespace System.Runtime.CompilerServices
{
    internal static class IsExternalInit { }
}
#endif
