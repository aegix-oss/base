# flat_hash_map 兼容说明

`base::flat_hash_map` 使用 C++20，独立于 Abseil 构建。接口与行为以本机 Abseil 20250512.2 为对照，重点覆盖当前项目及通用容器的常用需求，不承诺完整源码/ABI 兼容。

## 已补齐

- `flat_hash_map<Key, T, Hash, Eq, Allocator>`，支持字符串、整数、枚举、指针以及具有哈希器和比较器的自定义键。
- 键要求可复制构造，值要求可移动构造；不再强制值的移动构造为 `noexcept`。
- 构造：容量、范围、初始化列表、复制、移动、指定 allocator；支持常用范围/初始化列表类型推导。
- 自定义 Hash/Eq/Allocator，allocator 的 copy/move/swap 传播规则、复制构造的 allocator 选择及不等 allocator 的移动。
- `find/contains/count/equal_range/at/operator[]`；Hash/Eq 都提供 `is_transparent` 且可接受查询键时启用透明重载。
- `insert/emplace/emplace_hint/try_emplace/insert_or_assign`，包括范围、初始化列表和提示位置重载；支持分段构造和多参数构造值。
- `erase(key/iterator/const_iterator/range)`、`clear`、`base::erase_if`、`reserve/rehash`。
- `extract`、可修改键的 node handle、节点插入、不同 Hash/Eq 的 `merge`、成员/ADL `swap`、内容相等比较。
- `cbegin/cend/max_size/bucket_count/load_factor/max_load_factor/get_allocator/hash_function/key_eq` 及常用类型别名。
- 控制字节和槽位合并成一次 allocator 分配；普通元素不单独分配节点。

## 行为约定

- `erase(iterator)` 返回 `void`，不重排其他元素；范围删除返回后继迭代器。`erase(begin(), end())` 保留容量并清理墓碑。
- `try_emplace` 遇到重复键时不构造值，也不移动传入的 key/value；`insert_or_assign` 会赋值已有元素。
- `emplace` 的参数表达式仍在调用前求值，无法阻止 `make_unique` 等表达式事先分配；需要避免重复键构造时使用 `try_emplace(key, constructor_args...)`。
- 扩容/重整可能使全部元素迭代器及引用失效。元素迭代器跟随存储，所以 swap 和直接接管存储的移动保留它们；不等 allocator 下逐元素移动不保留它们。不要依赖旧的 end 迭代器。
- 无传播的 swap、节点插入、merge 要求 allocator 相等，与标准容器的使用前提一致。
- `at` 找不到键时抛出 `std::out_of_range`。分配/构造失败不会泄漏内存；重定位失败后旧键仍可查询，但已移动的值可能处于 moved-from 状态，不承诺所有异常都回滚值。Hash/Eq 自身的赋值或 swap 抛异常不提供额外保证。
- `max_load_factor()` 与对照版本一样返回 `1.0f`，setter 被忽略；实际增长阈值仍为约 7/8。容量取值、布局、迭代顺序不要求与 Abseil 相同。
- 默认哈希使用 `std::hash<Key>`（整数句柄有快速路径），再进行整数混合。`std::string/string_view` 等提供透明字符串查询；仅实现 `AbslHashValue` 的类型须改用自定义 Hash 或 `std::hash`。智能指针等类型的额外透明重载可由自定义 Hash/Eq 提供。

## 暂不补齐的高成本部分

- Abseil 完整哈希协议、平台特化和每表随机化。当前不是防哈希碰撞攻击的 keyed hash。
- 小表 SOO、原地墓碑清理、完整的 trivially-relocatable 优化；清理墓碑仍通过新表搬迁。
- Hashtablez 采样、迭代器 generation 诊断、每槽位 sanitizer 标记。可正常用 ASan 检测普通内存错误，但诊断范围不等同于 Abseil。
- 所有版本特有的扩展函数、边缘重载和完整类型推导组合。当前支持项目使用的标准接口组合，不宣称通过上游完整测试集。

节点提取使用一个独立分配的可变键值对，允许安全修改 `node.key()`；与 Abseil 内联 node handle 的成本不同。该成本不在 socket 注册表的查询/插入/删除路径中。

## 验证范围

SSE2 和 portable 两个版本均运行整数/字符串随机差分测试、碰撞与扩容测试、常用 API、allocator 资源归属、PMR、节点、异常注入和对象生命周期测试。Windows 上运行 IOCP/WFMO 全套回归及 ASan；Linux/macOS/ARM64 尚未实机验证。

常用 API 测试还对本机 Abseil 运行：其本地 MSVC 构建不接受跨 hasher 的 merge、PMR node handle 和本测试的 CTAD 用法，且不等非传播 allocator 对照触发了释放归属检查，因此这些用例保留为 base 独立验证，不计入共同通过范围。跨 hasher 的共同测试用节点转移替代。异常注入也仅验证 base 的自身保证。

测试用 `BASE_FLAT_HASH_MAP_PORTABLE` 强制通用实现；实际工程若设置此宏，应在相关翻译单元间保持一致。
