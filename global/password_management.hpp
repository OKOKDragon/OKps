#pragma once

/*
密码管理库

分为三层：
    password                     保存密码明文，析构时清零
    chacha20_poly1305_encryptor  对称认证加密（RFC 8439）
    password_manager             文件读写、密钥派生与记录管理

加密方案：
    主密码 --PBKDF2-HMAC-SHA256(salt, iterations)--> 主密钥（256 位）
    主密钥 --ChaCha20-Poly1305--> 数据密钥（256 位，密文存于文件头）
    数据密钥 --ChaCha20-Poly1305--> 每条记录的 encrypted_password

    每次更新文件都重新随机生成数据密钥，并逐条重新加密后整体写回。

内存安全：
    一切涉密缓冲区都在析构函数中逐字节清零，并通过 RAII 保证析构。
    明文只在单次操作的局部作用域内存在，用完立即清零。
*/

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace OKps
{
    class password;
    class chacha20_poly1305_encryptor;
    class password_manager;

    /*
    保存密码明文的类

    禁止复制，允许移动。移动后原对象被清空。
    析构时将明文字节全部置为0。
    */
    class password final
    {
    public:
        class rule;
    private:
        friend class chacha20_poly1305_encryptor;
        friend class password_manager;

        //密码明文
        std::string MEMBER_content;

        //将明文字节全部设置为0
        void INNER_clear() noexcept;
    public:
        //构造空密码
        password() noexcept;
        //根据规则随机生成密码
        explicit password(password::rule const & flag);
        //根据规则随机生成密码，指定允许的尝试次数
        explicit password(password::rule const & flag, std::uintmax_t try_count);
        //存储指定的密码
        explicit password(std::string const & content);
        //将涉密内存全部设置为0
        ~password() noexcept;

        password(password const &) = delete;
        void operator =(password const &) = delete;
        //移动后原对象 origin 被清空
        password(password && origin) noexcept;
        //移动后原对象 origin 被清空
        void operator =(password && origin) noexcept;

        //返回密码明文
        std::string const & content() const noexcept;
        //密码是否为空
        bool empty() const noexcept;
    };

    /*
    密码生成的规则

    规则是一棵不可变的表达式树，用 operator &&、operator ||、operator !
    进行逻辑组合。所有静态成员函数用于构造原子规则：

        rule::length(12, 20)                           长度范围是[12,20]
        rule::require_character("abc", 2)              至少使用2个 "abc" 中的字符
        rule::allow_character("0123456789")            允许但不强制使用数字
        rule::forbid_character(" ")                    禁止使用空格
        rule::require_string("@")                      必须包含 '@'
        rule::allow_string("_")                        允许但不强制包含 '_'
        rule::forbid_string("password")                禁止包含 "password"
        rule::forbid_string_insensitive("Zhang")       禁止包含任何大小写形式的 "zhang"
        rule::forbid_character_at_edge(".-")           开头和末尾不得是 '.' 或 '-'
        rule::forbid_string_at_edge("123")             开头和末尾不得出现 "123"

        rule::max_repeat_character("0123456789", 1)    每个数字各自最多出现1次
        rule::min_repeat_character("ab", 2)            字母a或b中至少有一个出现2次以上
        rule::max_repeat_string("ab", 1)               "ab" 最多出现1次
        rule::min_repeat_string("ab", 2)               "ab" 至少出现2次

        rule::require_prefix_character("abcdef")       首字符必须来自该集合
        rule::forbid_prefix_character("_")             首字符不能是 '_'
        rule::require_suffix_character("0123456789")   末字符必须是数字
        rule::forbid_suffix_character(".")             末字符不能是 '.'
        rule::require_prefix_string("A")               必须以 "A" 开头
        rule::require_suffix_string("!")               必须以 "!" 结尾
        rule::forbid_prefix_string("_")                不能以 "_" 开头
        rule::forbid_suffix_string(".")                不能以 "." 结尾

    字符集合按字节解释，即集合中的每个字节都是一个可选字符。
    需要多字节字符（例如汉字）时，请使用 require_string 等字符串规则。
    以 character 命名、接受 std::string 的规则把参数当作字符集合，单字符写成
    长度为1的字符串即可；以 string 命名、接受 std::string 的规则把参数当作
    字面字符串。字符串的"出现次数"按不重叠方式计数。
    forbid_string_insensitive 只折叠 ASCII 字母的大小写。

    否定规则：

    每条规则的否定都由 operator ! 直接作用于判定结果，因此始终符合命题逻辑，
    其中一部分可以化简成另一侧的等价形式：

        !length(a,b)                    长度 < a，或长度 > b
        !require_character(s,n)         集合 s 中的字符合计至多出现 n-1 个
        !forbid_character(s)            集合 s 中的字符至少出现 1 个
        !max_repeat_character(s,n)      集合 s 中至少有一个字符出现 n+1 次以上
        !min_repeat_character(s,n)      集合 s 中每个字符各自至多出现 n-1 次
        !max_repeat_string(t,n)         t 至少出现 n+1 次
        !min_repeat_string(t,n)         t 至多出现 n-1 次
        !require_string(t)              禁止包含 t
        !forbid_string(t)               必须包含 t
        !require_prefix_string(t)       不以 t 开头
        !forbid_prefix_string(t)        必须以 t 开头
        !require_prefix_character(s)    首字符不来自 s
        !forbid_prefix_character(s)     首字符来自 s
        （后缀、大小写不敏感版本同理）

    组合示例：

        auto flag = rule::length(16, 24)
            && rule::require_character("0123456789", 2)
            && rule::forbid_string("admin")
            && !rule::forbid_character_at_edge(".");

    手势密码（长度不超过9、每位数字互不重复）：

        auto flag = rule::length(4, 9)
            && rule::allow_character("0123456789")
            && rule::max_repeat_character("0123456789", 1);

    生成算法是"构造 + 拒绝采样"：先随机决定长度，再放置强制前缀、强制后缀、
    强制字符与强制字符串，其余位置在允许字符集中随机填充并遵守重复次数上限，
    最后用整棵规则树校验，不满足则重试。重试次数超过上限时抛出异常。
    */
    class password::rule final
    {
    private:
        //规则表达式树的节点
        class TYPE_node;
        using TYPE_node_pointer = std::shared_ptr<TYPE_node const>;

        //树的根节点。为空表示使用默认策略。
        TYPE_node_pointer MEMBER_root;

        explicit rule(TYPE_node_pointer root) noexcept;

        //判断 content 是否满足此规则
        bool INNER_satisfy(std::string const & content) const;
        //按此规则生成一个随机密码
        std::string INNER_generate(std::uintmax_t try_count = 512) const;

        friend class password;
    public:
        //默认构造：长度 12 到 20，字母、数字、可见符号，且不含空白字符
        rule() noexcept;
        ~rule() noexcept;
        rule(rule const & origin) noexcept;
        void operator =(rule const & origin) noexcept;
        rule(rule && origin) noexcept;
        void operator =(rule && origin) noexcept;

        //长度范围
        static rule length(std::size_t const minimum, std::size_t const maximum);
        //精确长度
        static rule length(std::size_t const exact_length);
        //强制使用集合 set 中的字符至少 count 个
        static rule require_character(std::string const & set, std::size_t const count = 1);
        //允许但不强制使用集合 set 中的字符
        static rule allow_character(std::string const & set);
        //禁止使用集合 set 中的字符
        static rule forbid_character(std::string const & set);
        //强制包含字符串 content
        static rule require_string(std::string const & content);
        //允许但不强制包含字符串 content
        static rule allow_string(std::string const & content);
        //禁止包含字符串 content
        static rule forbid_string(std::string const & content);
        //禁止集合 set 中的字符出现在开头或末尾
        static rule forbid_character_at_edge(std::string const & set);
        //禁止字符串 content 出现在开头或末尾
        static rule forbid_string_at_edge(std::string const & content);
        //禁止包含字符串 content，ASCII 字母不区分大小写
        static rule forbid_string_insensitive(std::string const & content);

        //集合 set 中的每个字符各自最多出现 count 次
        static rule max_repeat_character(std::string const & set, std::size_t const count);
        //集合 set 中至少有一个字符出现 count 次以上
        static rule min_repeat_character(std::string const & set, std::size_t const count);
        //字符串 content 在密码里最多出现 count 次，按不重叠方式计数
        static rule max_repeat_string(std::string const & content, std::size_t const count);
        //字符串 content 在密码里至少出现 count 次，按不重叠方式计数
        static rule min_repeat_string(std::string const & content, std::size_t const count);

        //首字符必须来自集合 set
        static rule require_prefix_character(std::string const & set);
        //末字符必须来自集合 set
        static rule require_suffix_character(std::string const & set);
        //首字符不能来自集合 set
        static rule forbid_prefix_character(std::string const & set);
        //末字符不能来自集合 set
        static rule forbid_suffix_character(std::string const & set);

        //必须以字符串 content 开头
        static rule require_prefix_string(std::string const & content);
        //必须以字符串 content 结尾
        static rule require_suffix_string(std::string const & content);
        //不能以字符串 content 开头
        static rule forbid_prefix_string(std::string const & content);
        //不能以字符串 content 结尾
        static rule forbid_suffix_string(std::string const & content);

        //逻辑与
        rule operator &&(rule const & right) const;
        //逻辑或
        rule operator ||(rule const & right) const;
        //逻辑非
        rule operator !() const;

        //空值：表示无效或冲突的规则
        static rule const invalid_rule;
        //判断当前规则是否有效
        bool valid() const noexcept;
        //比较两个规则是否相同（仅比较根节点类型，不深入比较整棵树）
        bool operator ==(rule const & right) const noexcept;
        bool operator !=(rule const & right) const noexcept;
    };

    /*
    ChaCha20-Poly1305 认证加密算法（RFC 8439）

    密文的二进制布局是 [nonce 12 字节][密文正文][tag 16 字节]，
    因此 ciphertext 自身即包含解密所需的全部信息。

    associated_data 是附加认证数据，不参与加密但参与认证。
    解密时必须给出完全相同的附加认证数据，否则认证失败并抛出异常。
    */
    class chacha20_poly1305_encryptor final
    {
    public:
        /*
        该算法的密钥，256 位
        */
        class key_type final
        {
        public:
            //密钥的字节数
            static constexpr std::size_t byte_length = 32;
        private:
            friend class chacha20_poly1305_encryptor;
            friend class password_manager;

            std::array<std::byte, byte_length> MEMBER_data;

            //用指定的字节构造密钥
            explicit key_type(std::array<std::byte, byte_length> const & data) noexcept;

            std::array<std::byte, byte_length> const & data() const noexcept;
        public:
            //随机生成一组合法的密钥
            key_type();
            ~key_type() noexcept;
            key_type(key_type const & origin);
            void operator =(key_type const & origin);
            //移动后原对象 origin 被清零
            key_type(key_type && origin) noexcept;
            //移动后原对象 origin 被清零
            void operator =(key_type && origin) noexcept;

            bool operator ==(key_type const & right) const noexcept;
            bool operator !=(key_type const & right) const noexcept;
        };

        /*
        明文，可以是字符串或任意二进制数据
        */
        class plaintext final
        {
        private:
            friend class chacha20_poly1305_encryptor;

            std::vector<std::byte> MEMBER_data;

            //将明文字节全部设置为0
            void INNER_clear() noexcept;
        public:
            plaintext() noexcept;
            plaintext(std::string const & content);
            plaintext(std::vector<std::byte> const & content);
            //将涉密内存全部设置为0
            ~plaintext() noexcept;
            plaintext(plaintext const & origin);
            void operator =(plaintext const & origin);
            plaintext(plaintext && origin) noexcept;
            void operator =(plaintext && origin) noexcept;

            std::vector<std::byte> const & data() const noexcept;
            //将明文按字节还原为字符串
            std::string string() const;
            std::size_t size() const noexcept;
            bool empty() const noexcept;
        };

        /*
        密文，二进制布局为 [nonce][密文正文][tag]
        */
        class ciphertext final
        {
        private:
            friend class chacha20_poly1305_encryptor;

            std::vector<std::byte> MEMBER_data;

            //从流中读取恰好 length 个字节
            void INNER_read(std::istream & source, std::streamsize const length);
        public:
            ciphertext() noexcept;
            ciphertext(std::string const & content);
            ciphertext(std::vector<std::byte> const & content);
            //直接从文件读取一段数据作为密文，减少建立缓存区、复制数据的开销
            ciphertext(std::ifstream & source, std::streamsize const length);
            //直接从文件读取一段数据作为密文，减少建立缓存区、复制数据的开销
            ciphertext(std::fstream & source, std::streamsize const length);
            ~ciphertext() noexcept;
            ciphertext(ciphertext const & origin);
            void operator =(ciphertext const & origin);
            ciphertext(ciphertext && origin) noexcept;
            void operator =(ciphertext && origin) noexcept;

            std::vector<std::byte> const & data() const noexcept;
            std::size_t size() const noexcept;
            bool empty() const noexcept;
        };
    private:
        //nonce 的字节数
        static std::size_t const nonce_length;
        //tag 的字节数
        static std::size_t const tag_length;

        key_type MEMBER_key;
    public:
        //key 为默认实参时，随机生成一组合法的密钥
        explicit chacha20_poly1305_encryptor(key_type const & key = key_type());
        ~chacha20_poly1305_encryptor() noexcept;
        chacha20_poly1305_encryptor(chacha20_poly1305_encryptor const & origin) noexcept;
        void operator =(chacha20_poly1305_encryptor const & origin) noexcept;
        chacha20_poly1305_encryptor(chacha20_poly1305_encryptor && origin) noexcept;
        void operator =(chacha20_poly1305_encryptor && origin) noexcept;

        //加密，输入明文，返回密文
        ciphertext encrypt(plaintext const & content, std::string const & associated_data = std::string()) const;
        //加密，输入密码，返回密文
        ciphertext encrypt(password const & content, std::string const & associated_data = std::string()) const;
        //解密，输入密文，返回明文。认证失败时抛出异常。
        plaintext decrypt(ciphertext const & content, std::string const & associated_data = std::string()) const;
    };

    /*
    密码管理器

    构造函数即确认主密码：文件不存在则创建，存在则用主密码校验文件头。
    主密码错误时构造失败并抛出异常。

    文件中长期只保存密文。主密码本身不写入任何地方，只存在于用户脑中。

    记录区只有 ID 和载荷长度是明文，sign 与 password 一起作为同一条记录的
    认证加密载荷。因此 sign 既不会泄露，也无法被篡改：任何改动都会导致认证失败，
    而载荷又把 ID 作为附加认证数据，所以记录也无法在 ID 之间调换。

    索引：
        构造时扫描一遍文件，建立 id -> 记录偏移 的索引，此后 find 与 generate_ID
        都不再扫描文件。索引只含 ID 和偏移，不含任何涉密数据，建索引也不需要解密。
        每次写入（create、change、remove）都会更换数据密钥并整体重写文件，
        因此索引在全量重写的过程中一并重建，重写成功后才整体替换旧索引；
        写入失败时文件与索引都保持原样。

        此类假定文件由本对象独占。若外部程序改写了文件，索引可能指向失效的偏移，
        此时认证解密会失败并抛出异常，而不会返回错误的数据。

        所有因为"文件字节与写入时不一致"而抛出的异常都是 verification_failure，
        调用方可以单独捕获它来识别篡改或损坏，并自行决定如何处理（例如从备份恢复）。
        主密码错误、文件无法打开、格式版本不支持等情形不会抛出该异常。
    */
    class password_manager final
    {
    public:
        //数据条目的唯一标识
        using id_type = std::uintmax_t;

        /*
        表示文件未通过完整性校验的异常

        出现此异常说明文件的字节与写入时不一致：文件被篡改、损坏，或被另一个文件
        替换。它只在检测到完整性破坏时抛出，与主密码错误、打开文件失败等区分开，
        便于调用方自行决定应对方式（例如提示用户并覆盖回自己的备份）。

        文件存在但长度不足一个文件头（包括长度为0）也属于此类，因为本库写出的
        文件必定包含完整的文件头，不会产生空文件。
        */
        class verification_failure;

        /*
        表示一条数据条目
        包含 ID、sign 和 password

        password 不可复制，故 entry 也不可复制，只可移动。
        移动后原对象 origin 的 ID 被置为0，sign 被清空，password 被清零。
        */
        class entry;

        //以下静态常量对调用方公开，便于外部工具/校验器读取文件头信息

        //文件标识
        static std::array<std::byte, 8> const magic;
        //文件格式版本（当前库写出的版本）
        static std::uint32_t const version;
        //支持的最小/最大文件格式版本（读文件时的范围）
        static std::uint32_t const supported_min_version;
        static std::uint32_t const supported_max_version;
        //V2 文件头末尾记录数量字段的字节数
        static std::streamoff const record_count_length;
        //文件头的字节数（由版本决定，V1 为 124，V2 为 132）
        static std::streamoff header_length_for(std::uint32_t const file_version) noexcept;
        //PBKDF2 迭代次数的上限：超过此值拒绝派生密钥，防止攻击者通过篡改文件头造成 DoS
        static std::uint32_t const max_iterations;

    private:
        //一条记录在文件中的位置信息
        struct TYPE_record_position final
        {
            //记录起始偏移
            std::streamoff begin;
            //加密的载荷字段的起始偏移
            std::streamoff payload_begin;
            //加密的载荷字段的字节数
            std::streamoff payload_length;

            TYPE_record_position() noexcept;
            ~TYPE_record_position() noexcept;
            TYPE_record_position(TYPE_record_position const & origin);
            void operator =(TYPE_record_position const & origin);
            TYPE_record_position(TYPE_record_position && origin) noexcept;
            void operator =(TYPE_record_position && origin) noexcept;
        };

        //新建文件头的字节数
        static std::streamoff const header_length;
        //PBKDF2 的迭代次数（新建文件时使用）
        static std::uint32_t const default_iterations;
        //验证器的 nonce 字节数
        static std::streamoff const verifier_nonce_length;
        //验证器的密文字节数
        static std::streamoff const verifier_ciphertext_length;
        //数据密钥的 nonce 字节数
        static std::streamoff const data_key_nonce_length;
        //数据密钥的密文字节数
        static std::streamoff const data_key_ciphertext_length;
        //长度字段的字节数
        static std::streamoff const length_field_length;

        //文件流。读操作会移动读指针，但对调用方无感知，故为 mutable
        mutable std::fstream MEMBER_file;
        std::filesystem::path MEMBER_path;
        //当前操作的文件格式版本（1 或 2）
        std::uint32_t MEMBER_file_version;
        //由主密码派生的主密钥，仅用于加解密数据密钥
        chacha20_poly1305_encryptor::key_type MEMBER_master_key;
        //PBKDF2 的盐值
        std::vector<std::byte> MEMBER_salt;
        //PBKDF2 的迭代次数
        std::uint32_t MEMBER_iterations;
        //V2 文件头中的记录数量（V1 固定为 0，不校验）
        std::uint64_t MEMBER_record_count;
        /*
        索引：ID -> 记录起始偏移

        用有序容器而非哈希容器，是因为有序容器可以直接取出最大 ID，
        使 generate_ID 无需再扫描文件。
        */
        std::map<id_type, std::streampos> MEMBER_index;

        //读取并校验文件头，失败则抛出异常
        void INNER_read_header();
        //创建全新的文件，写入文件头
        void INNER_create();
        //扫描文件，建立索引。只读记录头，不解密任何密码。
        void INNER_build_index();

        //用主密码和盐值派生主密钥
        static chacha20_poly1305_encryptor::key_type INNER_derive_key(password const & main_password, std::vector<std::byte> const & salt, std::uint32_t const iterations);
        //读取文件头中保存的数据密钥
        chacha20_poly1305_encryptor::key_type INNER_read_data_key() const;
        //写入文件头，其中包含用主密钥加密的数据密钥
        void INNER_write_header(std::fstream & target, chacha20_poly1305_encryptor::key_type const & data_key) const;

        //查找 id 对应记录在文件中的位置
        std::optional<TYPE_record_position> INNER_locate(id_type const id) const;
        //定位到文件开头之后的第一条记录
        std::streamoff INNER_records_begin() const;

        //重写整个文件：更换数据密钥，逐条重新加密，并在写入过程中重建索引
        //target 不为空时写入或替换该条目；target 为空时删除 id 对应的记录
        void INNER_rewrite(id_type const id, entry const * const target);
    public:
        //构造时确认主密码，否则直接构造失败
        password_manager(password const & main_password, std::filesystem::path const & file);
        ~password_manager() noexcept;

        //复制和移动都会导致文件流与密钥的所有权不明确，故全部弃置
        password_manager(password_manager const &) = delete;
        void operator =(password_manager const &) = delete;
        password_manager(password_manager &&) = delete;
        void operator =(password_manager &&) = delete;

        //查找条目
        //成功找到返回结果，没找到返回空值，严重错误（如内存分配失败等）抛异常
        //此函数不修改文件内容
        std::optional<entry> find(id_type const id) const;

        //修改条目
        //修改成功返回true，id 不存在返回false，严重错误（如内存分配失败等）抛异常
        //每次更新都会更换加密密钥
        bool change(entry const & target);

        //创建新条目
        //创建成功返回true，失败返回false，严重错误（如内存分配失败等）抛异常
        //如果 ID 重复，算作创建失败，返回false。sign 允许重复。
        bool create(entry const & target);

        //find 和 change 的结合
        //id 存在时将其替换为 target，并返回旧条目；不存在时创建 target，并返回空值
        std::optional<entry> find_change(entry const & target);

        //删除条目
        //删除成功返回true，id 不存在返回false，严重错误（如内存分配失败等）抛异常
        //删除同样会更换加密密钥并整体重写文件
        bool remove(id_type const id);

        //获取一个新的 ID，保证与文件中已有的 ID 都不重复
        //取当前最大 ID 加一，空文件时为1；ID 空间耗尽时抛出异常
        id_type generate_ID();
    private:
        /*
        还原文件流状态的 RAII 守卫
        析构时若未被 release，则将流复位到构造时记录的位置
        */
        class TYPE_stream_guard final
        {
        private:
            std::fstream & MEMBER_stream;
            std::streampos MEMBER_position;
            bool MEMBER_released;
        public:
            TYPE_stream_guard() = delete;
            explicit TYPE_stream_guard(std::fstream & stream);
            ~TYPE_stream_guard() noexcept;
            TYPE_stream_guard(TYPE_stream_guard const &) = delete;
            void operator =(TYPE_stream_guard const &) = delete;
            TYPE_stream_guard(TYPE_stream_guard &&) = delete;
            void operator =(TYPE_stream_guard &&) = delete;

            //不再需要还原
            void release() noexcept;
        };

        /*
        临时文件的 RAII 守卫
        析构时若未被 commit，则删除该临时文件
        */
        class TYPE_temporary_file final
        {
        private:
            std::filesystem::path MEMBER_path;
            bool MEMBER_committed;
        public:
            TYPE_temporary_file() noexcept;
            explicit TYPE_temporary_file(std::filesystem::path const & path);
            ~TYPE_temporary_file() noexcept;
            TYPE_temporary_file(TYPE_temporary_file const &) = delete;
            void operator =(TYPE_temporary_file const &) = delete;
            TYPE_temporary_file(TYPE_temporary_file &&) = delete;
            void operator =(TYPE_temporary_file &&) = delete;

            std::filesystem::path const & path() const noexcept;
            //不再删除该临时文件
            void commit() noexcept;
        };
    };

    /*
    password_manager::verification_failure 的定义
    */
    class password_manager::verification_failure final : public std::runtime_error
    {
    public:
        //用指定的消息构造异常
        explicit verification_failure(std::string const & message);
        ~verification_failure() noexcept override;

        verification_failure(verification_failure const & origin);
        void operator =(verification_failure const & origin);
        verification_failure(verification_failure && origin) noexcept;
        void operator =(verification_failure && origin) noexcept;
    };

    /*
    password_manager::entry 的定义
    */
    class password_manager::entry final
    {
    private:
        friend class password_manager;

        //条目的唯一标识
        id_type MEMBER_id;
        //条目的标识字符串，utf-8 编码
        //本身不涉密，但为了防篡改，写文件时与密码一起加密
        std::string MEMBER_sign;
        //条目的密码
        password MEMBER_password;
    public:
        //构造空条目：ID 为0，sign 与 password 均为空
        entry() noexcept;
        //用指定的内容构造条目
        entry(id_type const id, std::string const & sign, password const & content);
        //用指定的内容构造条目
        entry(id_type const id, std::string const & sign, password && content);
        ~entry() noexcept;

        entry(entry const &) = delete;
        void operator =(entry const &) = delete;
        //移动后原对象 origin 的 ID 被置为0，sign 被清空，password 被清零
        entry(entry && origin) noexcept;
        //移动后原对象 origin 的 ID 被置为0，sign 被清空，password 被清零
        void operator =(entry && origin) noexcept;

        id_type id() const noexcept;
        std::string const & sign() const noexcept;
        password const & content() const noexcept;
        password & content() noexcept;
    };
}
