#include "password_management.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace OKps
{
    /*
    密码学原语

    全部只依赖标准库：
        SHA-256              FIPS 180-4
        HMAC-SHA256          RFC 2104
        PBKDF2-HMAC-SHA256   RFC 8018
        ChaCha20             RFC 8439
        Poly1305             RFC 8439
        ChaCha20-Poly1305    RFC 8439

    这些名字只在实现文件内部可见，不对外暴露。
    */
    namespace
    {
        /*
        将一段内存逐字节设置为0

        使用 volatile 指针，防止编译器把"对即将释放的内存写入"优化掉
        */
        void secure_zero(void * const data, std::size_t const length) noexcept
        {
            volatile unsigned char * const pointer = static_cast<volatile unsigned char *>(data);
            for (std::size_t count = 0; count < length; count++)
            {
                pointer[count] = 0;
            }
        }

        //清零单个标量的便捷函数
        template <typename T>
        void secure_kill(T & value) noexcept
        {
            secure_zero(&value, sizeof(T));
        }

        //将字符串的内容清零
        void secure_clear(std::string & data) noexcept
        {
            if (not data.empty())
            {
                secure_zero(data.data(), data.size());
            }
            data.clear();
        }

        //将字节数组的内容清零
        void secure_clear(std::vector<std::byte> & data) noexcept
        {
            if (not data.empty())
            {
                secure_zero(data.data(), data.size());
            }
            data.clear();
        }

        //生成 length 个密码学安全的随机字节
        std::vector<std::byte> random_bytes(std::size_t const length)
        {
            std::vector<std::byte> result(length);
            std::random_device device;
            std::uniform_int_distribution<unsigned int> distribution(0, 255);
            for (auto & item : result)
            {
                item = static_cast<std::byte>(distribution(device));
            }
            return result;
        }

        //生成 [0,bound) 区间内的均匀随机下标，bound 为0时返回0
        std::size_t random_index(std::size_t const bound)
        {
            if (bound == 0)
            {
                return 0;
            }
            std::random_device device;
            std::uniform_int_distribution<std::size_t> distribution(0, bound - 1);
            return distribution(device);
        }

        //按小端序读取一个32位无符号整数
        std::uint32_t load_32_little_endian(std::byte const * const source) noexcept
        {
            return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[0]))
                | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[1])) << 8)
                | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[2])) << 16)
                | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[3])) << 24);
        }

        //按小端序写入一个32位无符号整数
        void store_32_little_endian(std::byte * const target, std::uint32_t const value) noexcept
        {
            target[0] = static_cast<std::byte>(value & 0xff);
            target[1] = static_cast<std::byte>((value >> 8) & 0xff);
            target[2] = static_cast<std::byte>((value >> 16) & 0xff);
            target[3] = static_cast<std::byte>((value >> 24) & 0xff);
        }

        //按大端序读取一个32位无符号整数
        std::uint32_t load_32_big_endian(std::byte const * const source) noexcept
        {
            return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[0])) << 24)
                | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[1])) << 16)
                | (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[2])) << 8)
                | static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(source[3]));
        }

        //按大端序写入一个32位无符号整数
        void store_32_big_endian(std::byte * const target, std::uint32_t const value) noexcept
        {
            target[0] = static_cast<std::byte>((value >> 24) & 0xff);
            target[1] = static_cast<std::byte>((value >> 16) & 0xff);
            target[2] = static_cast<std::byte>((value >> 8) & 0xff);
            target[3] = static_cast<std::byte>(value & 0xff);
        }

        //按大端序写入一个64位无符号整数
        void store_64_big_endian(std::byte * const target, std::uint64_t const value) noexcept
        {
            for (std::size_t count = 0; count < 8; count++)
            {
                target[count] = static_cast<std::byte>((value >> (8 * (7 - count))) & 0xff);
            }
        }

        //按小端序写入一个64位无符号整数
        void store_64_little_endian(std::byte * const target, std::uint64_t const value) noexcept
        {
            for (std::size_t count = 0; count < 8; count++)
            {
                target[count] = static_cast<std::byte>((value >> (8 * count)) & 0xff);
            }
        }

        //常数时间比较两段等长的内存，相等返回true
        bool constant_time_equal(std::byte const * const left, std::byte const * const right, std::size_t const length) noexcept
        {
            unsigned char difference = 0;
            for (std::size_t count = 0; count < length; count++)
            {
                difference |= static_cast<unsigned char>(std::to_integer<std::uint8_t>(left[count]) ^ std::to_integer<std::uint8_t>(right[count]));
            }
            return difference == 0;
        }

        /*
        SHA-256 哈希算法

        可以分多次 update 送入数据，最后调用 finish 取得摘要。
        finish 只能调用一次。
        */
        class TYPE_sha256 final
        {
        public:
            //摘要的字节数
            static constexpr std::size_t digest_length = 32;
        private:
            //分组长度
            static constexpr std::size_t block_length = 64;

            std::array<std::uint32_t, 8> MEMBER_state;
            std::array<std::byte, block_length> MEMBER_block;
            std::size_t MEMBER_block_used;
            std::uint64_t MEMBER_total_length;

            //处理一个完整的64字节分组
            void INNER_transform(std::byte const * const block) noexcept;
        public:
            TYPE_sha256() noexcept;
            ~TYPE_sha256() noexcept;
            TYPE_sha256(TYPE_sha256 const & origin) noexcept;
            void operator =(TYPE_sha256 const & origin) noexcept;
            TYPE_sha256(TYPE_sha256 && origin) noexcept;
            void operator =(TYPE_sha256 && origin) noexcept;

            //送入数据
            void update(std::byte const * const data, std::size_t const length) noexcept;
            //完成计算并返回摘要
            std::array<std::byte, digest_length> finish() noexcept;
        };

        //SHA-256 轮常数
        constexpr std::array<std::uint32_t, 64> const sha256_constant =
        {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
        };

        TYPE_sha256::TYPE_sha256() noexcept
            : MEMBER_state({ 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 })
            , MEMBER_block()
            , MEMBER_block_used(0)
            , MEMBER_total_length(0)
        {
        }

        TYPE_sha256::~TYPE_sha256() noexcept
        {
            secure_zero(this->MEMBER_state.data(), this->MEMBER_state.size() * sizeof(std::uint32_t));
            secure_zero(this->MEMBER_block.data(), this->MEMBER_block.size());
            this->MEMBER_block_used = 0;
            this->MEMBER_total_length = 0;
        }

        TYPE_sha256::TYPE_sha256(TYPE_sha256 const & origin) noexcept
            : MEMBER_state(origin.MEMBER_state)
            , MEMBER_block(origin.MEMBER_block)
            , MEMBER_block_used(origin.MEMBER_block_used)
            , MEMBER_total_length(origin.MEMBER_total_length)
        {
        }

        void TYPE_sha256::operator =(TYPE_sha256 const & origin) noexcept
        {
            if (this != std::addressof(origin))
            {
                this->MEMBER_state = origin.MEMBER_state;
                this->MEMBER_block = origin.MEMBER_block;
                this->MEMBER_block_used = origin.MEMBER_block_used;
                this->MEMBER_total_length = origin.MEMBER_total_length;
            }
        }

        TYPE_sha256::TYPE_sha256(TYPE_sha256 && origin) noexcept
            : MEMBER_state(origin.MEMBER_state)
            , MEMBER_block(origin.MEMBER_block)
            , MEMBER_block_used(origin.MEMBER_block_used)
            , MEMBER_total_length(origin.MEMBER_total_length)
        {
            secure_zero(origin.MEMBER_state.data(), origin.MEMBER_state.size() * sizeof(std::uint32_t));
            secure_zero(origin.MEMBER_block.data(), origin.MEMBER_block.size());
            origin.MEMBER_block_used = 0;
            origin.MEMBER_total_length = 0;
        }

        void TYPE_sha256::operator =(TYPE_sha256 && origin) noexcept
        {
            if (this != std::addressof(origin))
            {
                secure_zero(this->MEMBER_state.data(), this->MEMBER_state.size() * sizeof(std::uint32_t));
                secure_zero(this->MEMBER_block.data(), this->MEMBER_block.size());

                this->MEMBER_state = origin.MEMBER_state;
                this->MEMBER_block = origin.MEMBER_block;
                this->MEMBER_block_used = origin.MEMBER_block_used;
                this->MEMBER_total_length = origin.MEMBER_total_length;

                secure_zero(origin.MEMBER_state.data(), origin.MEMBER_state.size() * sizeof(std::uint32_t));
                secure_zero(origin.MEMBER_block.data(), origin.MEMBER_block.size());
                origin.MEMBER_block_used = 0;
                origin.MEMBER_total_length = 0;
            }
        }

        void TYPE_sha256::INNER_transform(std::byte const * const block) noexcept
        {
            std::array<std::uint32_t, 64> schedule;
            for (std::size_t count = 0; count < 16; count++)
            {
                schedule[count] = load_32_big_endian(block + 4 * count);
            }
            for (std::size_t count = 16; count < 64; count++)
            {
                std::uint32_t const s0 = std::rotr(schedule[count - 15], 7) ^ std::rotr(schedule[count - 15], 18) ^ (schedule[count - 15] >> 3);
                std::uint32_t const s1 = std::rotr(schedule[count - 2], 17) ^ std::rotr(schedule[count - 2], 19) ^ (schedule[count - 2] >> 10);
                schedule[count] = schedule[count - 16] + s0 + schedule[count - 7] + s1;
            }

            std::uint32_t a = this->MEMBER_state[0];
            std::uint32_t b = this->MEMBER_state[1];
            std::uint32_t c = this->MEMBER_state[2];
            std::uint32_t d = this->MEMBER_state[3];
            std::uint32_t e = this->MEMBER_state[4];
            std::uint32_t f = this->MEMBER_state[5];
            std::uint32_t g = this->MEMBER_state[6];
            std::uint32_t h = this->MEMBER_state[7];

            for (std::size_t count = 0; count < 64; count++)
            {
                std::uint32_t const s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
                std::uint32_t const choice = (e & f) ^ ((~e) & g);
                std::uint32_t const temp1 = h + s1 + choice + sha256_constant[count] + schedule[count];
                std::uint32_t const s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
                std::uint32_t const majority = (a & b) ^ (a & c) ^ (b & c);
                std::uint32_t const temp2 = s0 + majority;

                h = g;
                g = f;
                f = e;
                e = d + temp1;
                d = c;
                c = b;
                b = a;
                a = temp1 + temp2;
            }

            this->MEMBER_state[0] += a;
            this->MEMBER_state[1] += b;
            this->MEMBER_state[2] += c;
            this->MEMBER_state[3] += d;
            this->MEMBER_state[4] += e;
            this->MEMBER_state[5] += f;
            this->MEMBER_state[6] += g;
            this->MEMBER_state[7] += h;

            secure_zero(schedule.data(), schedule.size() * sizeof(std::uint32_t));
        }

        void TYPE_sha256::update(std::byte const * const data, std::size_t const length) noexcept
        {
            this->MEMBER_total_length += length;
            std::size_t position = 0;
            while (position < length)
            {
                if (this->MEMBER_block_used == 0 and length - position >= block_length)
                {
                    //整块数据直接处理，避免复制
                    this->INNER_transform(data + position);
                    position += block_length;
                    continue;
                }
                this->MEMBER_block[this->MEMBER_block_used] = data[position];
                this->MEMBER_block_used++;
                position++;
                if (this->MEMBER_block_used == block_length)
                {
                    this->INNER_transform(this->MEMBER_block.data());
                    this->MEMBER_block_used = 0;
                }
            }
        }

        std::array<std::byte, TYPE_sha256::digest_length> TYPE_sha256::finish() noexcept
        {
            std::uint64_t const bit_length = this->MEMBER_total_length * 8;

            //填充：先补一个0x80，再补0，直到长度模64等于56
            std::byte const marker = static_cast<std::byte>(0x80);
            std::byte const zero = static_cast<std::byte>(0x00);
            this->update(std::addressof(marker), 1);
            while (this->MEMBER_block_used != block_length - 8)
            {
                this->update(std::addressof(zero), 1);
            }

            //补上原始数据的比特长度
            std::array<std::byte, 8> length_bytes;
            store_64_big_endian(length_bytes.data(), bit_length);
            this->update(length_bytes.data(), length_bytes.size());

            //输出摘要
            std::array<std::byte, digest_length> result;
            for (std::size_t count = 0; count < 8; count++)
            {
                store_32_big_endian(result.data() + 4 * count, this->MEMBER_state[count]);
            }
            secure_zero(this->MEMBER_state.data(), this->MEMBER_state.size() * sizeof(std::uint32_t));
            secure_zero(this->MEMBER_block.data(), this->MEMBER_block.size());
            secure_zero(length_bytes.data(), length_bytes.size());
            this->MEMBER_block_used = 0;
            this->MEMBER_total_length = 0;
            return result;
        }

        //计算一段数据的 SHA-256 摘要
        std::array<std::byte, TYPE_sha256::digest_length> sha256(std::byte const * const data, std::size_t const length) noexcept
        {
            TYPE_sha256 worker;
            worker.update(data, length);
            return worker.finish();
        }

        /*
        HMAC-SHA256 消息认证码

        可以分多次 update 送入数据，最后调用 finish 取得结果。
        finish 只能调用一次。
        */
        class TYPE_hmac_sha256 final
        {
        private:
            static constexpr std::size_t block_length = 64;

            TYPE_sha256 MEMBER_inner;
            TYPE_sha256 MEMBER_outer;
        public:
            TYPE_hmac_sha256(std::byte const * const key, std::size_t const key_length) noexcept;
            ~TYPE_hmac_sha256() noexcept;
            TYPE_hmac_sha256(TYPE_hmac_sha256 const & origin) noexcept;
            void operator =(TYPE_hmac_sha256 const & origin) noexcept;
            TYPE_hmac_sha256(TYPE_hmac_sha256 && origin) noexcept;
            void operator =(TYPE_hmac_sha256 && origin) noexcept;

            void update(std::byte const * const data, std::size_t const length) noexcept;
            std::array<std::byte, TYPE_sha256::digest_length> finish() noexcept;
        };

        TYPE_hmac_sha256::TYPE_hmac_sha256(std::byte const * const key, std::size_t const key_length) noexcept
            : MEMBER_inner()
            , MEMBER_outer()
        {
            std::array<std::byte, block_length> inner_pad;
            std::array<std::byte, block_length> outer_pad;
            inner_pad.fill(static_cast<std::byte>(0x36));
            outer_pad.fill(static_cast<std::byte>(0x5c));

            if (key_length <= block_length)
            {
                for (std::size_t count = 0; count < key_length; count++)
                {
                    inner_pad[count] ^= key[count];
                    outer_pad[count] ^= key[count];
                }
            }
            else
            {
                //密钥超过一个分组时，先取它的摘要
                std::array<std::byte, TYPE_sha256::digest_length> const condensed = sha256(key, key_length);
                for (std::size_t count = 0; count < condensed.size(); count++)
                {
                    inner_pad[count] ^= condensed[count];
                    outer_pad[count] ^= condensed[count];
                }
            }

            this->MEMBER_inner.update(inner_pad.data(), inner_pad.size());
            this->MEMBER_outer.update(outer_pad.data(), outer_pad.size());
            secure_zero(inner_pad.data(), inner_pad.size());
            secure_zero(outer_pad.data(), outer_pad.size());
        }

        TYPE_hmac_sha256::~TYPE_hmac_sha256() noexcept
        {
        }

        TYPE_hmac_sha256::TYPE_hmac_sha256(TYPE_hmac_sha256 const & origin) noexcept
            : MEMBER_inner(origin.MEMBER_inner)
            , MEMBER_outer(origin.MEMBER_outer)
        {
        }

        void TYPE_hmac_sha256::operator =(TYPE_hmac_sha256 const & origin) noexcept
        {
            if (this != std::addressof(origin))
            {
                this->MEMBER_inner = origin.MEMBER_inner;
                this->MEMBER_outer = origin.MEMBER_outer;
            }
        }

        TYPE_hmac_sha256::TYPE_hmac_sha256(TYPE_hmac_sha256 && origin) noexcept
            : MEMBER_inner(std::move(origin.MEMBER_inner))
            , MEMBER_outer(std::move(origin.MEMBER_outer))
        {
        }

        void TYPE_hmac_sha256::operator =(TYPE_hmac_sha256 && origin) noexcept
        {
            if (this != std::addressof(origin))
            {
                this->MEMBER_inner = std::move(origin.MEMBER_inner);
                this->MEMBER_outer = std::move(origin.MEMBER_outer);
            }
        }

        void TYPE_hmac_sha256::update(std::byte const * const data, std::size_t const length) noexcept
        {
            this->MEMBER_inner.update(data, length);
        }

        std::array<std::byte, TYPE_sha256::digest_length> TYPE_hmac_sha256::finish() noexcept
        {
            std::array<std::byte, TYPE_sha256::digest_length> inner_digest = this->MEMBER_inner.finish();
            this->MEMBER_outer.update(inner_digest.data(), inner_digest.size());
            std::array<std::byte, TYPE_sha256::digest_length> result = this->MEMBER_outer.finish();
            secure_zero(inner_digest.data(), inner_digest.size());
            return result;
        }

        /*
        PBKDF2-HMAC-SHA256 密钥派生

        只输出一个摘要长度的密钥（32字节），足以覆盖本库用到的256位密钥。
        */
        std::array<std::byte, TYPE_sha256::digest_length> pbkdf2_hmac_sha256
        (
            std::byte const * const password,
            std::size_t const password_length,
            std::byte const * const salt,
            std::size_t const salt_length,
            std::uint32_t const iterations
        )
        {
            //PBKDF2 的迭代次数只允许在合理范围内，防止 DoS
            static constexpr std::uint32_t const pbkdf2_max_iterations = 100000000;
            if (iterations == 0)
            {
                throw std::invalid_argument("PBKDF2 的迭代次数不能为0");
            }
            if (iterations > pbkdf2_max_iterations)
            {
                throw std::invalid_argument("PBKDF2 的迭代次数超过允许上限");
            }

            //第一个分组的索引固定为1
            std::array<std::byte, 4> const block_index = { std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1} };

            //预先计算 key 预处理后的 HMAC 状态，供每次迭代复制使用，避免重复构造
            TYPE_hmac_sha256 const worker_template(password, password_length);

            TYPE_hmac_sha256 first = worker_template;
            first.update(salt, salt_length);
            first.update(block_index.data(), block_index.size());
            std::array<std::byte, TYPE_sha256::digest_length> u = first.finish();
            std::array<std::byte, TYPE_sha256::digest_length> result = u;

            for (std::uint32_t count = 1; count < iterations; count++)
            {
                TYPE_hmac_sha256 worker = worker_template;
                worker.update(u.data(), u.size());
                u = worker.finish();
                for (std::size_t position = 0; position < result.size(); position++)
                {
                    result[position] ^= u[position];
                }
            }

            secure_zero(u.data(), u.size());
            return result;
        }

        /*
        ChaCha20 流密码
        */
        void chacha20_quarter_round(std::uint32_t & a, std::uint32_t & b, std::uint32_t & c, std::uint32_t & d) noexcept
        {
            a += b;
            d ^= a;
            d = std::rotl(d, 16);
            c += d;
            b ^= c;
            b = std::rotl(b, 12);
            a += b;
            d ^= a;
            d = std::rotl(d, 8);
            c += d;
            b ^= c;
            b = std::rotl(b, 7);
        }

        //生成一个64字节的密钥流分组
        std::array<std::byte, 64> chacha20_block(std::byte const * const key, std::byte const * const nonce, std::uint32_t const counter) noexcept
        {
            std::uint32_t state[16];
            state[0] = 0x61707865;
            state[1] = 0x3320646e;
            state[2] = 0x79622d32;
            state[3] = 0x6b206574;
            for (std::size_t count = 0; count < 8; count++)
            {
                state[4 + count] = load_32_little_endian(key + 4 * count);
            }
            state[12] = counter;
            for (std::size_t count = 0; count < 3; count++)
            {
                state[13 + count] = load_32_little_endian(nonce + 4 * count);
            }

            std::uint32_t working[16];
            for (std::size_t count = 0; count < 16; count++)
            {
                working[count] = state[count];
            }

            for (std::size_t round = 0; round < 10; round++)
            {
                //列轮
                chacha20_quarter_round(working[0], working[4], working[8], working[12]);
                chacha20_quarter_round(working[1], working[5], working[9], working[13]);
                chacha20_quarter_round(working[2], working[6], working[10], working[14]);
                chacha20_quarter_round(working[3], working[7], working[11], working[15]);
                //对角轮
                chacha20_quarter_round(working[0], working[5], working[10], working[15]);
                chacha20_quarter_round(working[1], working[6], working[11], working[12]);
                chacha20_quarter_round(working[2], working[7], working[8], working[13]);
                chacha20_quarter_round(working[3], working[4], working[9], working[14]);
            }

            std::array<std::byte, 64> result;
            for (std::size_t count = 0; count < 16; count++)
            {
                store_32_little_endian(result.data() + 4 * count, working[count] + state[count]);
            }
            secure_zero(state, sizeof(state));
            secure_zero(working, sizeof(working));
            return result;
        }

        /*
        用 ChaCha20 密钥流异或一段数据
        加解密是同一个操作
        */
        void chacha20_xor
        (
            std::byte * const data,
            std::size_t const length,
            std::byte const * const key,
            std::byte const * const nonce,
            std::uint32_t const counter
        )
        {
            //检查计数器是否会溢出：ceil(length/64) 个块，最后一个块的计数器值不能超 UINT32_MAX
            std::size_t const blocks_needed = (length + 63) / 64;
            if (blocks_needed > 0 and static_cast<std::uint64_t>(counter) + blocks_needed - 1 > UINT32_MAX)
            {
                throw std::invalid_argument("ChaCha20 计数器溢出：数据长度超出单次加密上限");
            }

            std::size_t position = 0;
            std::uint32_t current = counter;
            while (position < length)
            {
                std::array<std::byte, 64> stream = chacha20_block(key, nonce, current);
                std::size_t const available = (std::min)(stream.size(), length - position);
                for (std::size_t count = 0; count < available; count++)
                {
                    data[position + count] ^= stream[count];
                }
                secure_zero(stream.data(), stream.size());
                position += available;
                current++;
            }
        }

        /*
        Poly1305 一次性消息认证码（流式上下文）

        key 是32字节的一次性密钥，前16字节为 r，后16字节为 s。
        内部用5个26位的肢体表示130位累加器。
        支持分多次 update 送入数据，最后调用 finish 取得标签。
        */
        class TYPE_poly1305 final
        {
        private:
            std::uint32_t r0, r1, r2, r3, r4;
            std::uint32_t s1, s2, s3, s4;
            std::uint32_t h0, h1, h2, h3, h4;
            std::array<std::byte, 16> block_buffer;
            std::size_t block_used;
            std::array<std::byte, 16> s_bytes;

            void INNER_process_block(std::byte const * const block, bool const is_full) noexcept
            {
                std::uint32_t const high_bit = is_full ? (static_cast<std::uint32_t>(1) << 24) : 0;

                h0 += (load_32_little_endian(block + 0) >> 0) & 0x3ffffff;
                h1 += (load_32_little_endian(block + 3) >> 2) & 0x3ffffff;
                h2 += (load_32_little_endian(block + 6) >> 4) & 0x3ffffff;
                h3 += (load_32_little_endian(block + 9) >> 6) & 0x3ffffff;
                h4 += (load_32_little_endian(block + 12) >> 8) | high_bit;

                std::uint64_t const d0 = static_cast<std::uint64_t>(h0) * r0 + static_cast<std::uint64_t>(h1) * s4 + static_cast<std::uint64_t>(h2) * s3 + static_cast<std::uint64_t>(h3) * s2 + static_cast<std::uint64_t>(h4) * s1;
                std::uint64_t d1 = static_cast<std::uint64_t>(h0) * r1 + static_cast<std::uint64_t>(h1) * r0 + static_cast<std::uint64_t>(h2) * s4 + static_cast<std::uint64_t>(h3) * s3 + static_cast<std::uint64_t>(h4) * s2;
                std::uint64_t d2 = static_cast<std::uint64_t>(h0) * r2 + static_cast<std::uint64_t>(h1) * r1 + static_cast<std::uint64_t>(h2) * r0 + static_cast<std::uint64_t>(h3) * s4 + static_cast<std::uint64_t>(h4) * s3;
                std::uint64_t d3 = static_cast<std::uint64_t>(h0) * r3 + static_cast<std::uint64_t>(h1) * r2 + static_cast<std::uint64_t>(h2) * r1 + static_cast<std::uint64_t>(h3) * r0 + static_cast<std::uint64_t>(h4) * s4;
                std::uint64_t d4 = static_cast<std::uint64_t>(h0) * r4 + static_cast<std::uint64_t>(h1) * r3 + static_cast<std::uint64_t>(h2) * r2 + static_cast<std::uint64_t>(h3) * r1 + static_cast<std::uint64_t>(h4) * r0;

                std::uint64_t carry = d0 >> 26;
                h0 = static_cast<std::uint32_t>(d0) & 0x3ffffff;
                d1 += carry;
                carry = d1 >> 26;
                h1 = static_cast<std::uint32_t>(d1) & 0x3ffffff;
                d2 += carry;
                carry = d2 >> 26;
                h2 = static_cast<std::uint32_t>(d2) & 0x3ffffff;
                d3 += carry;
                carry = d3 >> 26;
                h3 = static_cast<std::uint32_t>(d3) & 0x3ffffff;
                d4 += carry;
                carry = d4 >> 26;
                h4 = static_cast<std::uint32_t>(d4) & 0x3ffffff;
                h0 += static_cast<std::uint32_t>(carry) * 5;
                carry = h0 >> 26;
                h0 &= 0x3ffffff;
                h1 += static_cast<std::uint32_t>(carry);
            }

        public:
            TYPE_poly1305(std::byte const * const key) noexcept
                : block_used(0)
            {
                r0 = (load_32_little_endian(key + 0) >> 0) & 0x3ffffff;
                r1 = (load_32_little_endian(key + 3) >> 2) & 0x3ffff03;
                r2 = (load_32_little_endian(key + 6) >> 4) & 0x3ffc0ff;
                r3 = (load_32_little_endian(key + 9) >> 6) & 0x3f03fff;
                r4 = (load_32_little_endian(key + 12) >> 8) & 0x00fffff;

                s1 = r1 * 5;
                s2 = r2 * 5;
                s3 = r3 * 5;
                s4 = r4 * 5;

                h0 = 0;
                h1 = 0;
                h2 = 0;
                h3 = 0;
                h4 = 0;

                block_buffer.fill(std::byte{0});
                for (std::size_t count = 0; count < s_bytes.size(); count++)
                {
                    s_bytes[count] = key[16 + count];
                }
            }

            ~TYPE_poly1305() noexcept
            {
                secure_kill(r0); secure_kill(r1); secure_kill(r2); secure_kill(r3); secure_kill(r4);
                secure_kill(s1); secure_kill(s2); secure_kill(s3); secure_kill(s4);
                secure_kill(h0); secure_kill(h1); secure_kill(h2); secure_kill(h3); secure_kill(h4);
                secure_zero(block_buffer.data(), block_buffer.size());
                secure_zero(s_bytes.data(), s_bytes.size());
                secure_kill(block_used);
            }

            void update(std::byte const * const data, std::size_t const length) noexcept
            {
                std::size_t position = 0;

                //先填满缓冲区中已有的不完整块
                if (block_used > 0)
                {
                    std::size_t const take = (std::min)(block_buffer.size() - block_used, length);
                    for (std::size_t count = 0; count < take; count++)
                    {
                        block_buffer[block_used + count] = data[count];
                    }
                    block_used += take;
                    position += take;

                    if (block_used == block_buffer.size())
                    {
                        INNER_process_block(block_buffer.data(), true);
                        block_used = 0;
                    }
                }

                //处理完整块
                while (position + block_buffer.size() <= length)
                {
                    INNER_process_block(data + position, true);
                    position += block_buffer.size();
                }

                //剩余数据存入缓冲区
                if (position < length)
                {
                    std::size_t const remaining = length - position;
                    for (std::size_t count = 0; count < remaining; count++)
                    {
                        block_buffer[count] = data[position + count];
                    }
                    block_used = remaining;
                }
            }

            std::array<std::byte, 16> finish() noexcept
            {
                //处理最后的不完整块
                if (block_used > 0)
                {
                    block_buffer[block_used] = std::byte{0x01};
                    for (std::size_t count = block_used + 1; count < block_buffer.size(); count++)
                    {
                        block_buffer[count] = std::byte{0};
                    }
                    INNER_process_block(block_buffer.data(), false);
                    block_used = 0;
                }

                //最后再完整地传播一次进位
                std::uint32_t carry = h1 >> 26;
                h1 &= 0x3ffffff;
                h2 += carry;
                carry = h2 >> 26;
                h2 &= 0x3ffffff;
                h3 += carry;
                carry = h3 >> 26;
                h3 &= 0x3ffffff;
                h4 += carry;
                carry = h4 >> 26;
                h4 &= 0x3ffffff;
                h0 += carry * 5;
                carry = h0 >> 26;
                h0 &= 0x3ffffff;
                h1 += carry;

                //计算 h + 5 并与 h 比较，选择小于模数的那个
                std::uint32_t g0 = h0 + 5;
                std::uint32_t const g0_carry = g0 >> 26;
                g0 &= 0x3ffffff;
                std::uint32_t g1 = h1 + g0_carry;
                std::uint32_t const g1_carry = g1 >> 26;
                g1 &= 0x3ffffff;
                std::uint32_t g2 = h2 + g1_carry;
                std::uint32_t const g2_carry = g2 >> 26;
                g2 &= 0x3ffffff;
                std::uint32_t g3 = h3 + g2_carry;
                std::uint32_t const g3_carry = g3 >> 26;
                g3 &= 0x3ffffff;
                std::uint32_t const g4 = h4 + g3_carry - (static_cast<std::uint32_t>(1) << 26);

                //g4的最高位为1表示 h 小于模数，此时保留 h
                std::uint32_t const mask = (g4 >> 31) - 1;
                std::uint32_t const inverse_mask = ~mask;

                h0 = (h0 & inverse_mask) | (g0 & mask);
                h1 = (h1 & inverse_mask) | (g1 & mask);
                h2 = (h2 & inverse_mask) | (g2 & mask);
                h3 = (h3 & inverse_mask) | (g3 & mask);
                h4 = (h4 & inverse_mask) | (g4 & mask);

                //把5个26位肢体压回4个32位字
                std::uint32_t w0 = (h0 | (h1 << 26));
                std::uint32_t w1 = ((h1 >> 6) | (h2 << 20));
                std::uint32_t w2 = ((h2 >> 12) | (h3 << 14));
                std::uint32_t w3 = ((h3 >> 18) | (h4 << 8));

                //加上 s 并按小端序输出
                std::uint64_t sum = static_cast<std::uint64_t>(w0) + load_32_little_endian(s_bytes.data() + 0);
                w0 = static_cast<std::uint32_t>(sum);
                sum >>= 32;
                sum += static_cast<std::uint64_t>(w1) + load_32_little_endian(s_bytes.data() + 4);
                w1 = static_cast<std::uint32_t>(sum);
                sum >>= 32;
                sum += static_cast<std::uint64_t>(w2) + load_32_little_endian(s_bytes.data() + 8);
                w2 = static_cast<std::uint32_t>(sum);
                sum >>= 32;
                sum += static_cast<std::uint64_t>(w3) + load_32_little_endian(s_bytes.data() + 12);
                w3 = static_cast<std::uint32_t>(sum);

                std::array<std::byte, 16> result;
                store_32_little_endian(result.data() + 0, w0);
                store_32_little_endian(result.data() + 4, w1);
                store_32_little_endian(result.data() + 8, w2);
                store_32_little_endian(result.data() + 12, w3);

                secure_kill(w0); secure_kill(w1); secure_kill(w2); secure_kill(w3);
                return result;
            }
        };

        /*
        ChaCha20-Poly1305 认证加密（RFC 8439）

        ciphertext 的布局是 [nonce 12字节][密文正文][tag 16字节]
        */
        constexpr std::size_t aead_nonce_length = 12;
        constexpr std::size_t aead_tag_length = 16;

        //计算 ChaCha20-Poly1305 的认证标签（分段处理，避免临时 vector 复制）
        std::array<std::byte, aead_tag_length> aead_tag
        (
            std::byte const * const key,
            std::byte const * const nonce,
            std::byte const * const associated_data,
            std::size_t const associated_length,
            std::byte const * const cipher,
            std::size_t const cipher_length
        )
        {
            std::array<std::byte, 64> first_block = chacha20_block(key, nonce, 0);

            TYPE_poly1305 ctx(first_block.data());
            std::array<std::byte, 16> const zeros{};

            //AAD + padding 到 16 字节对齐
            if (associated_length > 0)
            {
                ctx.update(associated_data, associated_length);
            }
            std::size_t const aad_padding = (16 - (associated_length % 16)) % 16;
            if (aad_padding > 0)
            {
                ctx.update(zeros.data(), aad_padding);
            }

            //密文 + padding 到 16 字节对齐
            if (cipher_length > 0)
            {
                ctx.update(cipher, cipher_length);
            }
            std::size_t const cipher_padding = (16 - (cipher_length % 16)) % 16;
            if (cipher_padding > 0)
            {
                ctx.update(zeros.data(), cipher_padding);
            }

            //两个 64 位长度字段
            std::array<std::byte, 8> length_bytes;
            store_64_little_endian(length_bytes.data(), associated_length);
            ctx.update(length_bytes.data(), length_bytes.size());
            store_64_little_endian(length_bytes.data(), cipher_length);
            ctx.update(length_bytes.data(), length_bytes.size());

            std::array<std::byte, aead_tag_length> const result = ctx.finish();
            //first_block 前 32 字节是 Poly1305 的一次性密钥，用完立即清零
            secure_zero(first_block.data(), first_block.size());
            secure_zero(length_bytes.data(), length_bytes.size());
            return result;
        }

        //加密，返回 [nonce][密文正文][tag]
        std::vector<std::byte> aead_encrypt
        (
            std::byte const * const key,
            std::vector<std::byte> const & nonce,
            std::byte const * const associated_data,
            std::size_t const associated_length,
            std::byte const * const plain,
            std::size_t const plain_length
        )
        {
            if (nonce.size() != aead_nonce_length)
            {
                throw std::invalid_argument("ChaCha20-Poly1305 的 nonce 必须是12字节");
            }

            std::vector<std::byte> result;
            result.reserve(aead_nonce_length + plain_length + aead_tag_length);
            result.insert(result.end(), nonce.begin(), nonce.end());

            std::size_t const cipher_begin = result.size();
            result.resize(cipher_begin + plain_length);
            for (std::size_t count = 0; count < plain_length; count++)
            {
                result[cipher_begin + count] = plain[count];
            }
            //正文使用计数器1开始的密钥流
            chacha20_xor(result.data() + cipher_begin, plain_length, key, nonce.data(), 1);

            std::array<std::byte, aead_tag_length> const tag = aead_tag
            (
                key,
                nonce.data(),
                associated_data,
                associated_length,
                result.data() + cipher_begin,
                plain_length
            );
            result.insert(result.end(), tag.begin(), tag.end());
            return result;
        }

        /*
        解密，输入 [nonce][密文正文][tag]
        认证失败时返回 false，并保持 plain 不变
        */
        bool aead_decrypt
        (
            std::byte const * const key,
            std::byte const * const content,
            std::size_t const content_length,
            std::byte const * const associated_data,
            std::size_t const associated_length,
            std::vector<std::byte> & plain
        )
        {
            if (content_length < aead_nonce_length + aead_tag_length)
            {
                return false;
            }

            std::byte const * const nonce = content;
            std::byte const * const cipher = content + aead_nonce_length;
            std::size_t const cipher_length = content_length - aead_nonce_length - aead_tag_length;
            std::byte const * const tag = cipher + cipher_length;

            std::array<std::byte, aead_tag_length> const expected = aead_tag
            (
                key,
                nonce,
                associated_data,
                associated_length,
                cipher,
                cipher_length
            );
            if (not constant_time_equal(expected.data(), tag, aead_tag_length))
            {
                return false;
            }

            std::vector<std::byte> buffer(cipher_length);
            for (std::size_t count = 0; count < cipher_length; count++)
            {
                buffer[count] = cipher[count];
            }
            chacha20_xor(buffer.data(), cipher_length, key, nonce, 1);
            plain = std::move(buffer);
            return true;
        }

        //未指定字符集合时使用的默认字符集：可见 ASCII，不含空格与引号
        constexpr char const default_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!@#$%^&*()-_=+[]{};:,.<>?/~";
    }

    /*
    password
    */

    password::password() noexcept
        : MEMBER_content()
    {
    }

    password::password(password::rule const & flag)
        : password(flag, 512)
    {
    }

    password::password(password::rule const & flag, std::uintmax_t try_count)
        : MEMBER_content()
    {
        if (not flag.valid())
        {
            throw std::invalid_argument("密码规则无效，无法生成密码");
        }
        if (try_count == 0)
        {
            throw std::invalid_argument("尝试次数必须大于零");
        }
        this->MEMBER_content = flag.INNER_generate(try_count);
    }

    password::password(std::string const & content)
        : MEMBER_content(content)
    {
    }

    password::~password() noexcept
    {
        this->INNER_clear();
    }

    /*
    移动时用交换而不是 std::move

    std::string 的移动会把堆上的缓冲区直接转移，源对象残留的字节不会被清零；
    交换则让源对象拿到本对象那个从未存过明文的空串，任何实现下都不会留下明文。
    */
    password::password(password && origin) noexcept
        : MEMBER_content()
    {
        this->MEMBER_content.swap(origin.MEMBER_content);
    }

    void password::operator =(password && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            //旧明文先转入临时对象，由它的析构函数清零
            password discarded;
            this->MEMBER_content.swap(discarded.MEMBER_content);
            this->MEMBER_content.swap(origin.MEMBER_content);
        }
    }

    void password::INNER_clear() noexcept
    {
        secure_clear(this->MEMBER_content);
    }

    std::string const & password::content() const noexcept
    {
        return this->MEMBER_content;
    }

    bool password::empty() const noexcept
    {
        return this->MEMBER_content.empty();
    }

    namespace
    {
        //把 ASCII 大写字母转换为小写，其余字节保持不变
        std::string ascii_lowercase(std::string const & text)
        {
            std::string result(text);
            for (char & character : result)
            {
                if (character >= 'A' and character <= 'Z')
                {
                    character = static_cast<char>(character - 'A' + 'a');
                }
            }
            return result;
        }
    }

    /*
    password::rule::TYPE_node

    规则表达式树的节点。生成密码时先把它汇总成一组"正向约束"，
    构造出候选密码后，再用整棵树做一次完整校验。
    */
    class password::rule::TYPE_node final
    {
    public:
        enum class TYPE_kind
        {
            length,
            require_character,
            allow_character,
            forbid_character,
            require_string,
            allow_string,
            forbid_string,
            forbid_character_at_edge,
            forbid_string_at_edge,
            forbid_string_insensitive,
            max_repeat_character,
            min_repeat_character,
            min_repeat_string,
            max_repeat_string,
            require_prefix_character,
            require_suffix_character,
            forbid_prefix_character,
            forbid_suffix_character,
            require_prefix_string,
            require_suffix_string,
            forbid_prefix_string,
            forbid_suffix_string,
            conjunction,
            disjunction,
            negation,
            invalid
        };

        //从规则树中汇总出的正向约束
        struct TYPE_constraints final
        {
            bool has_length = false;
            std::size_t minimum_length = 0;
            std::size_t maximum_length = 0;
            bool has_alphabet = false;
            std::string alphabet;
            std::string required_characters;
            std::string forbidden_characters;
            std::vector<std::string> required_strings;
            std::vector<std::string> forbidden_strings;
            //(字符集合, 上限)：集合中每个字符各自最多出现这么多次
            std::vector<std::pair<std::string, std::size_t>> maximum_character_counts;
            //(字符集合, 上限)：集合中的字符总共最多出现这么多次
            std::vector<std::pair<std::string, std::size_t>> maximum_set_counts;
            //必须的前缀与后缀字符串
            bool has_prefix_string = false;
            std::string required_prefix_string;
            bool has_suffix_string = false;
            std::string required_suffix_string;
            //首字符、末字符必须来自的集合，多条规则取交集
            bool has_required_first = false;
            std::string required_first_characters;
            bool has_required_last = false;
            std::string required_last_characters;
            //首字符、末字符禁止使用的集合
            std::string forbidden_first_characters;
            std::string forbidden_last_characters;

            TYPE_constraints() noexcept = default;
            ~TYPE_constraints() noexcept = default;
            //约束对象只在生成过程中就地使用，不允许复制或移动
            TYPE_constraints(TYPE_constraints const & origin) = delete;
            void operator =(TYPE_constraints const & origin) = delete;
            TYPE_constraints(TYPE_constraints && origin) noexcept = delete;
            void operator =(TYPE_constraints && origin) noexcept = delete;
        };
    private:
        friend class password::rule;

        TYPE_kind MEMBER_kind;
        std::size_t MEMBER_minimum;
        std::size_t MEMBER_maximum;
        std::size_t MEMBER_count;
        std::string MEMBER_text;
        std::shared_ptr<TYPE_node const> MEMBER_left;
        std::shared_ptr<TYPE_node const> MEMBER_right;
    public:
        //按约束构造一个候选密码，无法构造时返回空
        static std::optional<std::string> INNER_build(TYPE_constraints const & constraints);
        TYPE_node() noexcept;
        //仅指定节点类型（用于 invalid 等特殊节点）
        explicit TYPE_node(TYPE_kind const kind) noexcept;
        //描述字符集合或字符串的节点
        TYPE_node(TYPE_kind const kind, std::string const & text);
        //描述"字符集合中至少出现 count 个"的节点
        TYPE_node(TYPE_kind const kind, std::string const & text, std::size_t const count);
        //描述长度区间的节点
        TYPE_node(TYPE_kind const kind, std::size_t const minimum, std::size_t const maximum);
        //描述逻辑组合的节点
        TYPE_node(TYPE_kind const kind, std::shared_ptr<TYPE_node const> left, std::shared_ptr<TYPE_node const> right);
        ~TYPE_node() noexcept;
        TYPE_node(TYPE_node const & origin);
        void operator =(TYPE_node const & origin);
        TYPE_node(TYPE_node && origin) noexcept;
        void operator =(TYPE_node && origin) noexcept;

        //判断一段内容是否满足本节点及其子树
        bool INNER_satisfy(std::string const & content) const;
        //把本节点及其子树汇总成正向约束
        void INNER_collect(TYPE_constraints & constraints, bool const negated) const;

        //把 source 与 target 求交集，has 表示 target 是否已经有内容
        static void INNER_restrict(std::string & target, bool & has, std::string const & source);
        //合并一个长度区间
        static void INNER_restrict_length(TYPE_constraints & constraints, std::size_t const minimum, std::size_t const maximum);
        //记录必须的前缀、后缀字符串，保留更长的那个
        static void INNER_require_prefix(TYPE_constraints & constraints, std::string const & text);
        static void INNER_require_suffix(TYPE_constraints & constraints, std::string const & text);
        //按不重叠方式统计 text 在 content 中的出现次数
        static std::size_t INNER_count_occurrences(std::string const & content, std::string const & text) noexcept;
    };

    password::rule::TYPE_node::TYPE_node() noexcept
        : MEMBER_kind(TYPE_kind::length)
        , MEMBER_minimum(0)
        , MEMBER_maximum(0)
        , MEMBER_count(0)
        , MEMBER_text()
        , MEMBER_left()
        , MEMBER_right()
    {
    }

    password::rule::TYPE_node::TYPE_node(TYPE_kind const kind) noexcept
        : MEMBER_kind(kind)
        , MEMBER_minimum(0)
        , MEMBER_maximum(0)
        , MEMBER_count(0)
        , MEMBER_text()
        , MEMBER_left()
        , MEMBER_right()
    {
    }

    password::rule::TYPE_node::TYPE_node(TYPE_kind const kind, std::string const & text)
        : MEMBER_kind(kind)
        , MEMBER_minimum(0)
        , MEMBER_maximum(0)
        , MEMBER_count(0)
        , MEMBER_text(text)
        , MEMBER_left()
        , MEMBER_right()
    {
    }

    password::rule::TYPE_node::TYPE_node(TYPE_kind const kind, std::string const & text, std::size_t const count)
        : MEMBER_kind(kind)
        , MEMBER_minimum(0)
        , MEMBER_maximum(0)
        , MEMBER_count(count)
        , MEMBER_text(text)
        , MEMBER_left()
        , MEMBER_right()
    {
    }

    password::rule::TYPE_node::TYPE_node(TYPE_kind const kind, std::size_t const minimum, std::size_t const maximum)
        : MEMBER_kind(kind)
        , MEMBER_minimum(minimum)
        , MEMBER_maximum(maximum)
        , MEMBER_count(0)
        , MEMBER_text()
        , MEMBER_left()
        , MEMBER_right()
    {
    }

    password::rule::TYPE_node::TYPE_node(TYPE_kind const kind, std::shared_ptr<TYPE_node const> left, std::shared_ptr<TYPE_node const> right)
        : MEMBER_kind(kind)
        , MEMBER_minimum(0)
        , MEMBER_maximum(0)
        , MEMBER_count(0)
        , MEMBER_text()
        , MEMBER_left(std::move(left))
        , MEMBER_right(std::move(right))
    {
    }

    password::rule::TYPE_node::~TYPE_node() noexcept
    {
        secure_clear(this->MEMBER_text);
    }

    password::rule::TYPE_node::TYPE_node(TYPE_node const & origin)
        : MEMBER_kind(origin.MEMBER_kind)
        , MEMBER_minimum(origin.MEMBER_minimum)
        , MEMBER_maximum(origin.MEMBER_maximum)
        , MEMBER_count(origin.MEMBER_count)
        , MEMBER_text(origin.MEMBER_text)
        , MEMBER_left(origin.MEMBER_left)
        , MEMBER_right(origin.MEMBER_right)
    {
    }

    void password::rule::TYPE_node::operator =(TYPE_node const & origin)
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_kind = origin.MEMBER_kind;
            this->MEMBER_minimum = origin.MEMBER_minimum;
            this->MEMBER_maximum = origin.MEMBER_maximum;
            this->MEMBER_count = origin.MEMBER_count;
            this->MEMBER_text = origin.MEMBER_text;
            this->MEMBER_left = origin.MEMBER_left;
            this->MEMBER_right = origin.MEMBER_right;
        }
    }

    password::rule::TYPE_node::TYPE_node(TYPE_node && origin) noexcept
        : MEMBER_kind(origin.MEMBER_kind)
        , MEMBER_minimum(origin.MEMBER_minimum)
        , MEMBER_maximum(origin.MEMBER_maximum)
        , MEMBER_count(origin.MEMBER_count)
        , MEMBER_text(std::move(origin.MEMBER_text))
        , MEMBER_left(std::move(origin.MEMBER_left))
        , MEMBER_right(std::move(origin.MEMBER_right))
    {
        origin.MEMBER_text.clear();
    }

    void password::rule::TYPE_node::operator =(TYPE_node && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_kind = origin.MEMBER_kind;
            this->MEMBER_minimum = origin.MEMBER_minimum;
            this->MEMBER_maximum = origin.MEMBER_maximum;
            this->MEMBER_count = origin.MEMBER_count;
            this->MEMBER_text = std::move(origin.MEMBER_text);
            this->MEMBER_left = std::move(origin.MEMBER_left);
            this->MEMBER_right = std::move(origin.MEMBER_right);
            origin.MEMBER_text.clear();
        }
    }

    void password::rule::TYPE_node::INNER_restrict(std::string & target, bool & has, std::string const & source)
    {
        if (not has)
        {
            target = source;
            has = true;
            return;
        }
        std::string result;
        for (char const character : target)
        {
            if (source.find(character) != std::string::npos and result.find(character) == std::string::npos)
            {
                result.push_back(character);
            }
        }
        target = result;
    }

    void password::rule::TYPE_node::INNER_restrict_length(TYPE_constraints & constraints, std::size_t const minimum, std::size_t const maximum)
    {
        if (constraints.has_length)
        {
            constraints.minimum_length = (std::max)(constraints.minimum_length, minimum);
            constraints.maximum_length = (std::min)(constraints.maximum_length, maximum);
            return;
        }
        constraints.has_length = true;
        constraints.minimum_length = minimum;
        constraints.maximum_length = maximum;
    }

    void password::rule::TYPE_node::INNER_require_prefix(TYPE_constraints & constraints, std::string const & text)
    {
        //同为首字符，两条要求的重叠部分只能是其中更长的那个
        if (constraints.has_prefix_string and constraints.required_prefix_string.size() >= text.size())
        {
            return;
        }
        constraints.has_prefix_string = true;
        constraints.required_prefix_string = text;
    }

    void password::rule::TYPE_node::INNER_require_suffix(TYPE_constraints & constraints, std::string const & text)
    {
        if (constraints.has_suffix_string and constraints.required_suffix_string.size() >= text.size())
        {
            return;
        }
        constraints.has_suffix_string = true;
        constraints.required_suffix_string = text;
    }

    std::size_t password::rule::TYPE_node::INNER_count_occurrences(std::string const & content, std::string const & text) noexcept
    {
        if (text.empty())
        {
            return 0;
        }
        std::size_t count = 0;
        std::size_t position = 0;
        while (true)
        {
            position = content.find(text, position);
            if (position == std::string::npos)
            {
                break;
            }
            count++;
            position += text.size();
        }
        return count;
    }

    bool password::rule::TYPE_node::INNER_satisfy(std::string const & content) const
    {
        switch (this->MEMBER_kind)
        {
        case TYPE_kind::length:
            {
                return content.size() >= this->MEMBER_minimum and content.size() <= this->MEMBER_maximum;
            }
        case TYPE_kind::require_character:
            {
                std::size_t found = 0;
                for (char const character : content)
                {
                    if (this->MEMBER_text.find(character) != std::string::npos)
                    {
                        found++;
                    }
                }
                return found >= this->MEMBER_count;
            }
        case TYPE_kind::allow_character:
            {
                return true;
            }
        case TYPE_kind::forbid_character:
            {
                for (char const character : content)
                {
                    if (this->MEMBER_text.find(character) != std::string::npos)
                    {
                        return false;
                    }
                }
                return true;
            }
        case TYPE_kind::require_string:
            {
                return content.find(this->MEMBER_text) != std::string::npos;
            }
        case TYPE_kind::allow_string:
            {
                return true;
            }
        case TYPE_kind::forbid_string:
            {
                return content.find(this->MEMBER_text) == std::string::npos;
            }
        case TYPE_kind::forbid_string_insensitive:
            {
                return ascii_lowercase(content).find(ascii_lowercase(this->MEMBER_text)) == std::string::npos;
            }
        case TYPE_kind::max_repeat_character:
            {
                for (char const target : this->MEMBER_text)
                {
                    std::size_t found = 0;
                    for (char const character : content)
                    {
                        if (character == target)
                        {
                            found++;
                        }
                    }
                    if (found > this->MEMBER_count)
                    {
                        return false;
                    }
                }
                return true;
            }
        case TYPE_kind::min_repeat_character:
            {
                for (char const target : this->MEMBER_text)
                {
                    std::size_t found = 0;
                    for (char const character : content)
                    {
                        if (character == target)
                        {
                            found++;
                        }
                    }
                    if (found >= this->MEMBER_count)
                    {
                        return true;
                    }
                }
                return false;
            }
        case TYPE_kind::min_repeat_string:
            {
                return INNER_count_occurrences(content, this->MEMBER_text) >= this->MEMBER_count;
            }
        case TYPE_kind::max_repeat_string:
            {
                return INNER_count_occurrences(content, this->MEMBER_text) <= this->MEMBER_count;
            }
        case TYPE_kind::forbid_character_at_edge:
            {
                if (content.empty())
                {
                    return true;
                }
                return this->MEMBER_text.find(content.front()) == std::string::npos
                    and this->MEMBER_text.find(content.back()) == std::string::npos;
            }
        case TYPE_kind::forbid_string_at_edge:
            {
                if (this->MEMBER_text.empty())
                {
                    return true;
                }
                return not content.starts_with(this->MEMBER_text)
                    and not content.ends_with(this->MEMBER_text);
            }
        case TYPE_kind::require_prefix_character:
            {
                return not content.empty() and this->MEMBER_text.find(content.front()) != std::string::npos;
            }
        case TYPE_kind::require_suffix_character:
            {
                return not content.empty() and this->MEMBER_text.find(content.back()) != std::string::npos;
            }
        case TYPE_kind::forbid_prefix_character:
            {
                return content.empty() or this->MEMBER_text.find(content.front()) == std::string::npos;
            }
        case TYPE_kind::forbid_suffix_character:
            {
                return content.empty() or this->MEMBER_text.find(content.back()) == std::string::npos;
            }
        case TYPE_kind::require_prefix_string:
            {
                return content.starts_with(this->MEMBER_text);
            }
        case TYPE_kind::require_suffix_string:
            {
                return content.ends_with(this->MEMBER_text);
            }
        case TYPE_kind::forbid_prefix_string:
            {
                return not content.starts_with(this->MEMBER_text);
            }
        case TYPE_kind::forbid_suffix_string:
            {
                return not content.ends_with(this->MEMBER_text);
            }
        case TYPE_kind::conjunction:
            {
                return this->MEMBER_left->INNER_satisfy(content)
                    and this->MEMBER_right->INNER_satisfy(content);
            }
        case TYPE_kind::disjunction:
            {
                return this->MEMBER_left->INNER_satisfy(content)
                    or this->MEMBER_right->INNER_satisfy(content);
            }
        case TYPE_kind::negation:
            {
                return not this->MEMBER_left->INNER_satisfy(content);
            }
        case TYPE_kind::invalid:
            {
                return false;
            }
        }
        return false;
    }

    /*
    汇总正向约束

    negated 表示当前处在奇数个"非"之下。规则树的判定永远是 not(left->satisfy)，
    所以这里的转换只影响"能不能构造出候选密码"，不会影响正确性：凡是无法给出
    正向约束的情况都不产生约束，交给最终校验兜底。

    可以化简的否定都在此展开，例如"至多 n 次"的否定是"至少 n+1 次"，
    而"至少 n 次"的否定是"至多 n-1 次"。
    */
    void password::rule::TYPE_node::INNER_collect(TYPE_constraints & constraints, bool const negated) const
    {
        switch (this->MEMBER_kind)
        {
        case TYPE_kind::length:
            {
                if (not negated)
                {
                    INNER_restrict_length(constraints, this->MEMBER_minimum, this->MEMBER_maximum);
                    break;
                }
                //否定：长度小于下限，或大于上限，随机挑一侧
                if (this->MEMBER_minimum > 0 and random_index(2) == 0)
                {
                    INNER_restrict_length(constraints, 0, this->MEMBER_minimum - 1);
                    break;
                }
                std::size_t const upper = this->MEMBER_maximum + 33;
                if (upper < this->MEMBER_maximum)
                {
                    break;
                }
                INNER_restrict_length(constraints, this->MEMBER_maximum + 1, upper);
                break;
            }
        case TYPE_kind::require_character:
            {
                if (not negated)
                {
                    std::size_t const count = this->MEMBER_count;
                    for (std::size_t position = 0; position < count; position++)
                    {
                        constraints.required_characters.push_back(this->MEMBER_text[random_index(this->MEMBER_text.size())]);
                    }
                    break;
                }
                //否定：集合中的字符合计至多出现 count-1 个
                if (this->MEMBER_count == 0)
                {
                    break;
                }
                if (this->MEMBER_count == 1)
                {
                    constraints.forbidden_characters += this->MEMBER_text;
                    break;
                }
                constraints.maximum_set_counts.push_back(std::make_pair(this->MEMBER_text, this->MEMBER_count - 1));
                break;
            }
        case TYPE_kind::allow_character:
            {
                if (negated)
                {
                    break;
                }
                constraints.has_alphabet = true;
                constraints.alphabet += this->MEMBER_text;
                break;
            }
        case TYPE_kind::forbid_character:
            {
                if (not negated)
                {
                    constraints.forbidden_characters += this->MEMBER_text;
                    break;
                }
                //否定：集合中的字符至少出现1个
                if (not this->MEMBER_text.empty())
                {
                    constraints.required_characters.push_back(this->MEMBER_text[random_index(this->MEMBER_text.size())]);
                }
                break;
            }
        case TYPE_kind::require_string:
            {
                if (negated)
                {
                    constraints.forbidden_strings.push_back(this->MEMBER_text);
                }
                else
                {
                    constraints.required_strings.push_back(this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::allow_string:
            {
                break;
            }
        case TYPE_kind::forbid_string:
            {
                if (negated)
                {
                    constraints.required_strings.push_back(this->MEMBER_text);
                }
                else
                {
                    constraints.forbidden_strings.push_back(this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_string_insensitive:
            {
                //否定：必须包含该字符串，直接放入原样即可满足"忽略大小写地包含"
                if (negated)
                {
                    constraints.required_strings.push_back(this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::max_repeat_character:
            {
                if (negated)
                {
                    //否定：集合中至少有一个字符出现 count+1 次以上
                    std::size_t const count = this->MEMBER_count + 1;
                    if (count == 0)
                    {
                        break;
                    }
                    char const chosen = this->MEMBER_text[random_index(this->MEMBER_text.size())];
                    for (std::size_t position = 0; position < count; position++)
                    {
                        constraints.required_characters.push_back(chosen);
                    }
                    break;
                }
                if (this->MEMBER_count == 0)
                {
                    constraints.forbidden_characters += this->MEMBER_text;
                    break;
                }
                constraints.maximum_character_counts.push_back(std::make_pair(this->MEMBER_text, this->MEMBER_count));
                break;
            }
        case TYPE_kind::min_repeat_character:
            {
                if (negated)
                {
                    //否定：集合中每个字符各自至多出现 count-1 次
                    if (this->MEMBER_count == 0)
                    {
                        break;
                    }
                    if (this->MEMBER_count == 1)
                    {
                        constraints.forbidden_characters += this->MEMBER_text;
                        break;
                    }
                    constraints.maximum_character_counts.push_back(std::make_pair(this->MEMBER_text, this->MEMBER_count - 1));
                    break;
                }
                //至少有一个字符出现 count 次以上，固定选一个字符重复放置
                if (this->MEMBER_count == 0)
                {
                    break;
                }
                char const chosen = this->MEMBER_text[random_index(this->MEMBER_text.size())];
                for (std::size_t position = 0; position < this->MEMBER_count; position++)
                {
                    constraints.required_characters.push_back(chosen);
                }
                break;
            }
        case TYPE_kind::min_repeat_string:
            {
                if (negated)
                {
                    //否定：至多出现 count-1 次
                    if (this->MEMBER_count == 0)
                    {
                        break;
                    }
                    if (this->MEMBER_count == 1)
                    {
                        constraints.forbidden_strings.push_back(this->MEMBER_text);
                    }
                    break;
                }
                for (std::size_t position = 0; position < this->MEMBER_count; position++)
                {
                    constraints.required_strings.push_back(this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::max_repeat_string:
            {
                if (negated)
                {
                    //否定：至少出现 count+1 次
                    std::size_t const count = this->MEMBER_count + 1;
                    if (count == 0)
                    {
                        break;
                    }
                    for (std::size_t position = 0; position < count; position++)
                    {
                        constraints.required_strings.push_back(this->MEMBER_text);
                    }
                    break;
                }
                if (this->MEMBER_count == 0)
                {
                    constraints.forbidden_strings.push_back(this->MEMBER_text);
                }
                //其余情况无法在构造阶段约束，交给最终校验
                break;
            }
        case TYPE_kind::require_prefix_character:
            {
                if (negated)
                {
                    constraints.forbidden_first_characters += this->MEMBER_text;
                }
                else
                {
                    INNER_restrict(constraints.required_first_characters, constraints.has_required_first, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::require_suffix_character:
            {
                if (negated)
                {
                    constraints.forbidden_last_characters += this->MEMBER_text;
                }
                else
                {
                    INNER_restrict(constraints.required_last_characters, constraints.has_required_last, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_prefix_character:
            {
                if (negated)
                {
                    INNER_restrict(constraints.required_first_characters, constraints.has_required_first, this->MEMBER_text);
                }
                else
                {
                    constraints.forbidden_first_characters += this->MEMBER_text;
                }
                break;
            }
        case TYPE_kind::forbid_suffix_character:
            {
                if (negated)
                {
                    INNER_restrict(constraints.required_last_characters, constraints.has_required_last, this->MEMBER_text);
                }
                else
                {
                    constraints.forbidden_last_characters += this->MEMBER_text;
                }
                break;
            }
        case TYPE_kind::require_prefix_string:
            {
                if (not negated)
                {
                    INNER_require_prefix(constraints, this->MEMBER_text);
                }
                //否定是"不以该字符串开头"，无法正向构造
                break;
            }
        case TYPE_kind::require_suffix_string:
            {
                if (not negated)
                {
                    INNER_require_suffix(constraints, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_prefix_string:
            {
                if (negated)
                {
                    INNER_require_prefix(constraints, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_suffix_string:
            {
                if (negated)
                {
                    INNER_require_suffix(constraints, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_character_at_edge:
            {
                if (not negated)
                {
                    constraints.forbidden_first_characters += this->MEMBER_text;
                    constraints.forbidden_last_characters += this->MEMBER_text;
                    break;
                }
                //否定：首字符或末字符来自集合，随机固定一侧
                if (random_index(2) == 0)
                {
                    INNER_restrict(constraints.required_first_characters, constraints.has_required_first, this->MEMBER_text);
                }
                else
                {
                    INNER_restrict(constraints.required_last_characters, constraints.has_required_last, this->MEMBER_text);
                }
                break;
            }
        case TYPE_kind::forbid_string_at_edge:
            {
                //否定：以该字符串开头或结尾，随机固定一侧
                if (negated and not this->MEMBER_text.empty())
                {
                    if (random_index(2) == 0)
                    {
                        INNER_require_prefix(constraints, this->MEMBER_text);
                    }
                    else
                    {
                        INNER_require_suffix(constraints, this->MEMBER_text);
                    }
                }
                break;
            }
        case TYPE_kind::conjunction:
            {
                if (negated)
                {
                    break;
                }
                this->MEMBER_left->INNER_collect(constraints, false);
                this->MEMBER_right->INNER_collect(constraints, false);
                break;
            }
        case TYPE_kind::disjunction:
            {
                if (negated)
                {
                    break;
                }
                //随机选一个分支，另一个分支由最终校验兜底
                if (random_index(2) == 0)
                {
                    this->MEMBER_left->INNER_collect(constraints, false);
                }
                else
                {
                    this->MEMBER_right->INNER_collect(constraints, false);
                }
                break;
            }
        case TYPE_kind::negation:
            {
                this->MEMBER_left->INNER_collect(constraints, not negated);
                break;
            }
        case TYPE_kind::invalid:
            {
                break;
            }
        }
    }

    std::optional<std::string> password::rule::TYPE_node::INNER_build(TYPE_constraints const & constraints)
    {
        std::size_t const minimum = constraints.has_length ? constraints.minimum_length : 12;
        std::size_t const maximum = constraints.has_length ? constraints.maximum_length : 20;
        if (maximum < minimum)
        {
            return std::nullopt;
        }

        //先算出必须放置的内容占多少长度
        std::size_t required_length = constraints.required_characters.size();
        for (auto const & item : constraints.required_strings)
        {
            required_length += item.size();
        }
        if (constraints.has_prefix_string)
        {
            required_length += constraints.required_prefix_string.size();
        }
        if (constraints.has_suffix_string)
        {
            required_length += constraints.required_suffix_string.size();
        }
        if (required_length > maximum)
        {
            return std::nullopt;
        }

        std::size_t const lower = (std::max)(minimum, required_length);
        std::size_t const length = lower + random_index(maximum - lower + 1);

        std::string base;
        if (constraints.has_alphabet)
        {
            base = constraints.alphabet;
        }
        else
        {
            base = default_alphabet;
        }

        std::string usable;
        for (char const character : base)
        {
            if (constraints.forbidden_characters.find(character) != std::string::npos)
            {
                continue;
            }
            if (usable.find(character) != std::string::npos)
            {
                continue;
            }
            usable.push_back(character);
        }

        //首字符与末字符各自可用的集合
        std::string first_usable;
        for (char const character : usable)
        {
            if (constraints.forbidden_first_characters.find(character) != std::string::npos)
            {
                continue;
            }
            if (constraints.has_required_first and constraints.required_first_characters.find(character) == std::string::npos)
            {
                continue;
            }
            first_usable.push_back(character);
        }

        std::string last_usable;
        for (char const character : usable)
        {
            if (constraints.forbidden_last_characters.find(character) != std::string::npos)
            {
                continue;
            }
            if (constraints.has_required_last and constraints.required_last_characters.find(character) == std::string::npos)
            {
                continue;
            }
            last_usable.push_back(character);
        }

        if (length == 1)
        {
            std::string both;
            for (char const character : first_usable)
            {
                if (last_usable.find(character) != std::string::npos)
                {
                    both.push_back(character);
                }
            }
            first_usable = both;
            last_usable = both;
        }

        std::string result(length, '\0');
        std::vector<bool> occupied(length, false);

        //把 text 放到从 start 开始的位置，已占用且字符相同的位置可以重叠
        auto const place = [&](std::size_t const start, std::string const & text) -> bool
        {
            if (start > length or text.size() > length - start)
            {
                return false;
            }
            for (std::size_t offset = 0; offset < text.size(); offset++)
            {
                if (occupied[start + offset] and result[start + offset] != text[offset])
                {
                    return false;
                }
            }
            for (std::size_t offset = 0; offset < text.size(); offset++)
            {
                result[start + offset] = text[offset];
                occupied[start + offset] = true;
            }
            return true;
        };

        //先放强制前缀与强制后缀
        if (constraints.has_prefix_string and not place(0, constraints.required_prefix_string))
        {
            return std::nullopt;
        }
        if (constraints.has_suffix_string
            and not place(length - constraints.required_suffix_string.size(), constraints.required_suffix_string))
        {
            return std::nullopt;
        }

        //再放必须包含的字符串
        for (auto const & item : constraints.required_strings)
        {
            if (item.empty())
            {
                continue;
            }
            if (item.size() > length)
            {
                return std::nullopt;
            }
            bool placed = false;
            for (std::size_t trial = 0; trial < 32; trial++)
            {
                std::size_t const start = random_index(length - item.size() + 1);
                if (place(start, item))
                {
                    placed = true;
                    break;
                }
            }
            if (not placed)
            {
                return std::nullopt;
            }
        }

        //再放必须包含的单个字符
        for (char const character : constraints.required_characters)
        {
            bool placed = false;
            for (std::size_t trial = 0; trial < 32; trial++)
            {
                std::size_t const position = random_index(length);
                if (occupied[position])
                {
                    continue;
                }
                result[position] = character;
                occupied[position] = true;
                placed = true;
                break;
            }
            if (not placed)
            {
                return std::nullopt;
            }
        }

        //统计已经放好的字符次数，供重复次数上限使用
        std::map<char, std::size_t> used;
        for (std::size_t position = 0; position < length; position++)
        {
            if (occupied[position])
            {
                used[result[position]]++;
            }
        }

        //检查再加入一个 character 是否会超出重复次数上限
        auto const within_limit = [&](char const character) -> bool
        {
            for (auto const & item : constraints.maximum_character_counts)
            {
                if (item.first.find(character) == std::string::npos)
                {
                    continue;
                }
                auto const found = used.find(character);
                if (found != used.end() and found->second >= item.second)
                {
                    return false;
                }
            }
            for (auto const & item : constraints.maximum_set_counts)
            {
                if (item.first.find(character) == std::string::npos)
                {
                    continue;
                }
                std::size_t total = 0;
                for (char const member : item.first)
                {
                    auto const found = used.find(member);
                    if (found != used.end())
                    {
                        total += found->second;
                    }
                }
                if (total >= item.second)
                {
                    return false;
                }
            }
            return true;
        };

        //其余位置从可用字符集中随机填充
        for (std::size_t position = 0; position < length; position++)
        {
            if (occupied[position])
            {
                continue;
            }
            std::string const & source = (position == 0)
                ? first_usable
                : ((position + 1 == length) ? last_usable : usable);
            std::string candidates;
            for (char const character : source)
            {
                if (within_limit(character))
                {
                    candidates.push_back(character);
                }
            }
            if (candidates.empty())
            {
                return std::nullopt;
            }
            char const chosen = candidates[random_index(candidates.size())];
            result[position] = chosen;
            occupied[position] = true;
            used[chosen]++;
        }

        return result;
    }

    /*
    password::rule
    */

    password::rule::rule() noexcept
        : MEMBER_root()
    {
    }

    password::rule::rule(TYPE_node_pointer root) noexcept
        : MEMBER_root(std::move(root))
    {
    }

    password::rule::~rule() noexcept = default;

    password::rule::rule(rule const & origin) noexcept = default;

    void password::rule::operator =(rule const & origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_root = origin.MEMBER_root;
        }
    }

    password::rule::rule(rule && origin) noexcept = default;

    void password::rule::operator =(rule && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_root = std::move(origin.MEMBER_root);
        }
    }

    password::rule const password::rule::invalid_rule = password::rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::invalid));

    bool password::rule::valid() const noexcept
    {
        if (this->MEMBER_root == nullptr)
        {
            return true;
        }
        return this->MEMBER_root->MEMBER_kind != TYPE_node::TYPE_kind::invalid;
    }

    bool password::rule::operator ==(rule const & right) const noexcept
    {
        if (this->MEMBER_root == nullptr and right.MEMBER_root == nullptr)
        {
            return true;
        }
        if (this->MEMBER_root == nullptr or right.MEMBER_root == nullptr)
        {
            return false;
        }
        return this->MEMBER_root->MEMBER_kind == right.MEMBER_root->MEMBER_kind;
    }

    bool password::rule::operator !=(rule const & right) const noexcept
    {
        return not (*this == right);
    }

    password::rule password::rule::length(std::size_t const minimum, std::size_t const maximum)
    {
        if (maximum < minimum)
        {
            throw std::invalid_argument("密码长度的上限不能小于下限");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::length, minimum, maximum));
    }

    password::rule password::rule::length(std::size_t const exact_length)
    {
        return password::rule::length(exact_length, exact_length);
    }

    password::rule password::rule::require_character(std::string const & set, std::size_t const count)
    {
        if (set.empty())
        {
            throw std::invalid_argument("必须出现的字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_character, set, count));
    }

    password::rule password::rule::allow_character(std::string const & set)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::allow_character, set));
    }

    password::rule password::rule::forbid_character(std::string const & set)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_character, set));
    }

    password::rule password::rule::require_string(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("必须包含的字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_string, text));
    }

    password::rule password::rule::allow_string(std::string const & text)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::allow_string, text));
    }

    password::rule password::rule::forbid_string(std::string const & text)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_string, text));
    }

    password::rule password::rule::forbid_character_at_edge(std::string const & set)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_character_at_edge, set));
    }

    password::rule password::rule::forbid_string_at_edge(std::string const & text)
    {
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_string_at_edge, text));
    }

    password::rule password::rule::forbid_string_insensitive(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("禁止包含的字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_string_insensitive, text));
    }

    password::rule password::rule::max_repeat_character(std::string const & set, std::size_t const count)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::max_repeat_character, set, count));
    }

    password::rule password::rule::min_repeat_character(std::string const & set, std::size_t const count)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        //"至少有一个字符出现 n 次以上"
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::min_repeat_character, set, count));
    }

    password::rule password::rule::max_repeat_string(std::string const & text, std::size_t const count)
    {
        if (text.empty())
        {
            throw std::invalid_argument("字符串不能为空");
        }
        //单字节字符串的出现次数就是该字符的出现次数，交给字符集合规则处理
        if (text.size() == 1)
        {
            return max_repeat_character(text, count);
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::max_repeat_string, text, count));
    }

    password::rule password::rule::min_repeat_string(std::string const & text, std::size_t const count)
    {
        if (text.empty())
        {
            throw std::invalid_argument("字符串不能为空");
        }
        if (text.size() == 1)
        {
            return min_repeat_character(text, count);
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::min_repeat_string, text, count));
    }

    password::rule password::rule::require_prefix_character(std::string const & set)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_prefix_character, set));
    }

    password::rule password::rule::require_suffix_character(std::string const & set)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_suffix_character, set));
    }

    password::rule password::rule::forbid_prefix_character(std::string const & set)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_prefix_character, set));
    }

    password::rule password::rule::forbid_suffix_character(std::string const & set)
    {
        if (set.empty())
        {
            throw std::invalid_argument("字符集合不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_suffix_character, set));
    }

    password::rule password::rule::require_prefix_string(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("前缀字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_prefix_string, text));
    }

    password::rule password::rule::require_suffix_string(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("后缀字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::require_suffix_string, text));
    }

    password::rule password::rule::forbid_prefix_string(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("前缀字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_prefix_string, text));
    }

    password::rule password::rule::forbid_suffix_string(std::string const & text)
    {
        if (text.empty())
        {
            throw std::invalid_argument("后缀字符串不能为空");
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::forbid_suffix_string, text));
    }

    password::rule password::rule::operator &&(rule const & right) const
    {
        //无效规则短路：invalid && anything = invalid
        if (not this->valid() or not right.valid())
        {
            return invalid_rule;
        }

        //基础冲突检测：仅当两个操作数都是原子规则时进行
        if (this->MEMBER_root != nullptr and right.MEMBER_root != nullptr)
        {
            auto const left_kind = this->MEMBER_root->MEMBER_kind;
            auto const right_kind = right.MEMBER_root->MEMBER_kind;

            //长度区间交集为空
            if (left_kind == TYPE_node::TYPE_kind::length and right_kind == TYPE_node::TYPE_kind::length)
            {
                std::size_t const left_min = this->MEMBER_root->MEMBER_minimum;
                std::size_t const left_max = this->MEMBER_root->MEMBER_maximum;
                std::size_t const right_min = right.MEMBER_root->MEMBER_minimum;
                std::size_t const right_max = right.MEMBER_root->MEMBER_maximum;
                if (left_max < right_min or right_max < left_min)
                {
                    return invalid_rule;
                }
            }

            //require_character 与 forbid_character 集合完全相同
            if ((left_kind == TYPE_node::TYPE_kind::require_character and right_kind == TYPE_node::TYPE_kind::forbid_character)
                or (left_kind == TYPE_node::TYPE_kind::forbid_character and right_kind == TYPE_node::TYPE_kind::require_character))
            {
                if (this->MEMBER_root->MEMBER_text == right.MEMBER_root->MEMBER_text)
                {
                    return invalid_rule;
                }
            }

            //require_string 与 forbid_string 完全相同
            if ((left_kind == TYPE_node::TYPE_kind::require_string and right_kind == TYPE_node::TYPE_kind::forbid_string)
                or (left_kind == TYPE_node::TYPE_kind::forbid_string and right_kind == TYPE_node::TYPE_kind::require_string))
            {
                if (this->MEMBER_root->MEMBER_text == right.MEMBER_root->MEMBER_text)
                {
                    return invalid_rule;
                }
            }
        }

        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::conjunction, this->MEMBER_root, right.MEMBER_root));
    }

    password::rule password::rule::operator ||(rule const & right) const
    {
        //无效规则短路：invalid || anything = anything
        if (not this->valid())
        {
            return right;
        }
        if (not right.valid())
        {
            return *this;
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::disjunction, this->MEMBER_root, right.MEMBER_root));
    }

    password::rule password::rule::operator !() const
    {
        //无效规则短路：!invalid = invalid
        if (not this->valid())
        {
            return invalid_rule;
        }
        return rule(std::make_shared<TYPE_node const>(TYPE_node::TYPE_kind::negation, this->MEMBER_root, nullptr));
    }

    bool password::rule::INNER_satisfy(std::string const & content) const
    {
        if (this->MEMBER_root == nullptr)
        {
            return true;
        }
        return this->MEMBER_root->INNER_satisfy(content);
    }

    std::string password::rule::INNER_generate(std::uintmax_t try_count) const
    {
        for (std::uintmax_t attempt = 0; attempt < try_count; attempt++)
        {
            TYPE_node::TYPE_constraints constraints;
            if (this->MEMBER_root != nullptr)
            {
                this->MEMBER_root->INNER_collect(constraints, false);
            }
            std::optional<std::string> candidate = TYPE_node::INNER_build(constraints);
            if (not candidate.has_value())
            {
                continue;
            }
            if (this->INNER_satisfy(candidate.value()))
            {
                return candidate.value();
            }
            secure_clear(candidate.value());
        }
        throw std::runtime_error("无法生成满足给定规则的密码");
    }

    /*
    chacha20_poly1305_encryptor::key_type

    随机生成或由指定字节构造的256位密钥。
    析构、移动后源对象、构造失败时都会把密钥字节清零。
    */

    chacha20_poly1305_encryptor::key_type::key_type(std::array<std::byte, byte_length> const & data) noexcept
        : MEMBER_data(data)
    {
    }

    std::array<std::byte, chacha20_poly1305_encryptor::key_type::byte_length> const &
        chacha20_poly1305_encryptor::key_type::data() const noexcept
    {
        return this->MEMBER_data;
    }

    chacha20_poly1305_encryptor::key_type::key_type()
        : MEMBER_data()
    {
        //直接就地生成，不经过额外的缓冲区
        try
        {
            std::random_device device;
            std::uniform_int_distribution<unsigned int> distribution(0, 255);
            for (auto & item : this->MEMBER_data)
            {
                item = static_cast<std::byte>(distribution(device));
            }
        }
        catch (...)
        {
            secure_zero(this->MEMBER_data.data(), this->MEMBER_data.size());
            throw;
        }
    }

    chacha20_poly1305_encryptor::key_type::~key_type() noexcept
    {
        secure_zero(this->MEMBER_data.data(), this->MEMBER_data.size());
    }

    chacha20_poly1305_encryptor::key_type::key_type(key_type const & origin)
        : MEMBER_data(origin.MEMBER_data)
    {
    }

    void chacha20_poly1305_encryptor::key_type::operator =(key_type const & origin)
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_data = origin.MEMBER_data;
        }
    }

    chacha20_poly1305_encryptor::key_type::key_type(key_type && origin) noexcept
        : MEMBER_data(origin.MEMBER_data)
    {
        secure_zero(origin.MEMBER_data.data(), origin.MEMBER_data.size());
    }

    void chacha20_poly1305_encryptor::key_type::operator =(key_type && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_data = origin.MEMBER_data;
            secure_zero(origin.MEMBER_data.data(), origin.MEMBER_data.size());
        }
    }

    bool chacha20_poly1305_encryptor::key_type::operator ==(key_type const & right) const noexcept
    {
        return constant_time_equal(this->MEMBER_data.data(), right.MEMBER_data.data(), byte_length);
    }

    bool chacha20_poly1305_encryptor::key_type::operator !=(key_type const & right) const noexcept
    {
        return not this->operator ==(right);
    }

    /*
    chacha20_poly1305_encryptor::plaintext

    明文只存在于本对象的生命周期内，析构时全部字节清零。
    */

    chacha20_poly1305_encryptor::plaintext::plaintext() noexcept
        : MEMBER_data()
    {
    }

    chacha20_poly1305_encryptor::plaintext::plaintext(std::string const & content)
        : MEMBER_data(content.size())
    {
        for (std::size_t count = 0; count < content.size(); count++)
        {
            this->MEMBER_data[count] = static_cast<std::byte>(static_cast<unsigned char>(content[count]));
        }
    }

    chacha20_poly1305_encryptor::plaintext::plaintext(std::vector<std::byte> const & content)
        : MEMBER_data(content)
    {
    }

    void chacha20_poly1305_encryptor::plaintext::INNER_clear() noexcept
    {
        secure_clear(this->MEMBER_data);
    }

    chacha20_poly1305_encryptor::plaintext::~plaintext() noexcept
    {
        this->INNER_clear();
    }

    chacha20_poly1305_encryptor::plaintext::plaintext(plaintext const & origin)
        : MEMBER_data(origin.MEMBER_data)
    {
    }

    void chacha20_poly1305_encryptor::plaintext::operator =(plaintext const & origin)
    {
        if (this != std::addressof(origin))
        {
            //先完整复制，成功后再交换，失败时 *this 保持原样
            plaintext temporary(origin);
            this->MEMBER_data.swap(temporary.MEMBER_data);
        }
    }

    chacha20_poly1305_encryptor::plaintext::plaintext(plaintext && origin) noexcept
        : MEMBER_data()
    {
        this->MEMBER_data.swap(origin.MEMBER_data);
    }

    void chacha20_poly1305_encryptor::plaintext::operator =(plaintext && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            //旧内容随 discarded 一起被清零
            plaintext discarded;
            this->MEMBER_data.swap(discarded.MEMBER_data);
            this->MEMBER_data.swap(origin.MEMBER_data);
        }
    }

    std::vector<std::byte> const & chacha20_poly1305_encryptor::plaintext::data() const noexcept
    {
        return this->MEMBER_data;
    }

    std::string chacha20_poly1305_encryptor::plaintext::string() const
    {
        std::string result(this->MEMBER_data.size(), '\0');
        for (std::size_t count = 0; count < this->MEMBER_data.size(); count++)
        {
            result[count] = static_cast<char>(std::to_integer<unsigned char>(this->MEMBER_data[count]));
        }
        return result;
    }

    std::size_t chacha20_poly1305_encryptor::plaintext::size() const noexcept
    {
        return this->MEMBER_data.size();
    }

    bool chacha20_poly1305_encryptor::plaintext::empty() const noexcept
    {
        return this->MEMBER_data.empty();
    }

    /*
    chacha20_poly1305_encryptor::ciphertext

    密文允许长期保存，因此不需要清零。
    */

    chacha20_poly1305_encryptor::ciphertext::ciphertext() noexcept
        : MEMBER_data()
    {
    }

    chacha20_poly1305_encryptor::ciphertext::ciphertext(std::string const & content)
        : MEMBER_data(content.size())
    {
        for (std::size_t count = 0; count < content.size(); count++)
        {
            this->MEMBER_data[count] = static_cast<std::byte>(static_cast<unsigned char>(content[count]));
        }
    }

    chacha20_poly1305_encryptor::ciphertext::ciphertext(std::vector<std::byte> const & content)
        : MEMBER_data(content)
    {
    }

    void chacha20_poly1305_encryptor::ciphertext::INNER_read(std::istream & source, std::streamsize const length)
    {
        if (length < 0)
        {
            throw std::invalid_argument("密文长度不能为负数");
        }
        std::vector<std::byte> buffer(static_cast<std::size_t>(length));
        if (length > 0)
        {
            std::streampos const position = source.tellg();
            try
            {
                source.read(reinterpret_cast<char *>(buffer.data()), length);
                if (source.gcount() != length)
                {
                    throw std::runtime_error("无法从流中读取完整的密文");
                }
            }
            catch (...)
            {
                //失败时把流恢复成读取之前的位置与状态
                source.clear();
                if (position != std::streampos(-1))
                {
                    source.seekg(position);
                }
                throw;
            }
        }
        this->MEMBER_data = std::move(buffer);
    }

    chacha20_poly1305_encryptor::ciphertext::ciphertext(std::ifstream & source, std::streamsize const length)
        : MEMBER_data()
    {
        this->INNER_read(source, length);
    }

    chacha20_poly1305_encryptor::ciphertext::ciphertext(std::fstream & source, std::streamsize const length)
        : MEMBER_data()
    {
        this->INNER_read(source, length);
    }

    chacha20_poly1305_encryptor::ciphertext::~ciphertext() noexcept = default;

    chacha20_poly1305_encryptor::ciphertext::ciphertext(ciphertext const & origin)
        : MEMBER_data(origin.MEMBER_data)
    {
    }

    void chacha20_poly1305_encryptor::ciphertext::operator =(ciphertext const & origin)
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_data = origin.MEMBER_data;
        }
    }

    chacha20_poly1305_encryptor::ciphertext::ciphertext(ciphertext && origin) noexcept
        : MEMBER_data(std::move(origin.MEMBER_data))
    {
    }

    void chacha20_poly1305_encryptor::ciphertext::operator =(ciphertext && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_data = std::move(origin.MEMBER_data);
        }
    }

    std::vector<std::byte> const & chacha20_poly1305_encryptor::ciphertext::data() const noexcept
    {
        return this->MEMBER_data;
    }

    std::size_t chacha20_poly1305_encryptor::ciphertext::size() const noexcept
    {
        return this->MEMBER_data.size();
    }

    bool chacha20_poly1305_encryptor::ciphertext::empty() const noexcept
    {
        return this->MEMBER_data.empty();
    }

    /*
    chacha20_poly1305_encryptor

    nonce 每次加密就地随机生成，加密完成立即清零。
    */

    std::size_t const chacha20_poly1305_encryptor::nonce_length = aead_nonce_length;
    std::size_t const chacha20_poly1305_encryptor::tag_length = aead_tag_length;

    chacha20_poly1305_encryptor::chacha20_poly1305_encryptor(key_type const & key)
        : MEMBER_key(key)
    {
    }

    chacha20_poly1305_encryptor::~chacha20_poly1305_encryptor() noexcept = default;

    chacha20_poly1305_encryptor::chacha20_poly1305_encryptor(chacha20_poly1305_encryptor const & origin) noexcept
        : MEMBER_key(origin.MEMBER_key)
    {
    }

    void chacha20_poly1305_encryptor::operator =(chacha20_poly1305_encryptor const & origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_key = origin.MEMBER_key;
        }
    }

    chacha20_poly1305_encryptor::chacha20_poly1305_encryptor(chacha20_poly1305_encryptor && origin) noexcept
        : MEMBER_key(std::move(origin.MEMBER_key))
    {
    }

    void chacha20_poly1305_encryptor::operator =(chacha20_poly1305_encryptor && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_key = std::move(origin.MEMBER_key);
        }
    }

    chacha20_poly1305_encryptor::ciphertext chacha20_poly1305_encryptor::encrypt
    (
        plaintext const & content,
        std::string const & associated_data
    ) const
    {
        std::vector<std::byte> nonce = random_bytes(nonce_length);
        try
        {
            std::vector<std::byte> encrypted = aead_encrypt
            (
                this->MEMBER_key.data().data(),
                nonce,
                reinterpret_cast<std::byte const *>(associated_data.data()),
                associated_data.size(),
                content.MEMBER_data.data(),
                content.MEMBER_data.size()
            );
            secure_clear(nonce);
            ciphertext result;
            result.MEMBER_data = std::move(encrypted);
            return result;
        }
        catch (...)
        {
            secure_clear(nonce);
            throw;
        }
    }

    chacha20_poly1305_encryptor::ciphertext chacha20_poly1305_encryptor::encrypt
    (
        password const & content,
        std::string const & associated_data
    ) const
    {
        //临时明文对象在语句结束时析构并清零
        plaintext const temporary(content.MEMBER_content);
        return this->encrypt(temporary, associated_data);
    }

    chacha20_poly1305_encryptor::plaintext chacha20_poly1305_encryptor::decrypt
    (
        ciphertext const & content,
        std::string const & associated_data
    ) const
    {
        std::vector<std::byte> decrypted;
        bool const valid = aead_decrypt
        (
            this->MEMBER_key.data().data(),
            content.MEMBER_data.data(),
            content.MEMBER_data.size(),
            reinterpret_cast<std::byte const *>(associated_data.data()),
            associated_data.size(),
            decrypted
        );
        if (not valid)
        {
            throw std::runtime_error("密文认证失败：密钥或附加认证数据不匹配，或者密文已损坏");
        }
        plaintext result;
        result.MEMBER_data = std::move(decrypted);
        return result;
    }

    /*
    password_manager

    文件布局（所有整数均为小端序，长度字段为64位无符号整数）：

        [magic 8][version 4][salt 16][iterations 4]
        [verifier 32 = nonce 12 + 密文 4 + tag 16]
        [data_key 60 = nonce 12 + 密文 32 + tag 16]
        [记录 0][记录 1]...

    每条记录：

        [id 8][payload_length 8][payload]

    其中 payload 是 [nonce 12][密文][tag 16]，密文的明文是

        [sign_length 8][sign][password]

    verifier 的明文是一个固定常量，用主密钥加密后写入文件头，解密并比对成功
    即说明主密码正确。data_key 的明文是数据密钥，同样用主密钥加密后写入文件头。

    只有 ID 与载荷长度是明文：它们不涉密，且足以在不做任何解密的前提下建立索引。
    sign 与 password 一起被认证加密，因此 sign 既不会泄露，也无法被篡改；
    载荷以 ID 作为附加认证数据，所以记录也无法在 ID 之间调换或拼接。

    写入时先在原文件同目录创建临时文件，完整写好后用 rename 原子替换，
    因此任何一步失败都不会破坏原文件。
    */
    namespace
    {
        //盐值的字节数
        constexpr std::size_t salt_length = 16;
        //验证器明文的字节数
        constexpr std::size_t verifier_plaintext_length = 4;
        //数据密钥明文的字节数
        constexpr std::size_t data_key_plaintext_length = 32;
        //ID 字段与长度字段的字节数
        constexpr std::size_t field_length = 8;
        //AEAD 的额外开销：nonce 与 tag
        constexpr std::streamoff aead_overhead = 28;

        //验证器的明文：一个固定常量，解密后与它比对即可确认主密码
        std::array<std::byte, verifier_plaintext_length> const verifier_value =
        {
            std::byte{0x4f}, std::byte{0x4b}, std::byte{0x70}, std::byte{0x73}
        };

        //V2 文件格式：验证器和数据密钥都用完整的文件头字段作为 AAD。
        //这样 magic / version / salt / iterations / record_count 中任何一个被外部篡改都会导致
        //Poly1305 tag 不匹配，从而在解密阶段被检出。
        //AAD 布局 = magic(8) || version_le(4) || salt(16) || iterations_le(4) || record_count_le(8) = 40 字节。
        std::string make_full_header_aad
        (
            std::array<std::byte, 8> const & magic_bytes,
            std::uint32_t const file_version,
            std::vector<std::byte> const & salt,
            std::uint32_t const iterations,
            std::uint64_t const record_count
        )
        {
            std::string aad;
            aad.reserve(40);
            aad.append(reinterpret_cast<char const *>(magic_bytes.data()), magic_bytes.size());

            std::array<std::byte, 4> buffer{};
            store_32_little_endian(buffer.data(), file_version);
            aad.append(reinterpret_cast<char const *>(buffer.data()), buffer.size());

            aad.append(reinterpret_cast<char const *>(salt.data()), salt.size());

            store_32_little_endian(buffer.data(), iterations);
            aad.append(reinterpret_cast<char const *>(buffer.data()), buffer.size());

            std::array<std::byte, 8> big_buffer{};
            store_64_little_endian(big_buffer.data(), record_count);
            aad.append(reinterpret_cast<char const *>(big_buffer.data()), big_buffer.size());

            return aad;
        }

        //从流中读取恰好 length 个字节
        void read_all(std::istream & source, std::byte * const target, std::streamsize const length)
        {
            source.read(reinterpret_cast<char *>(target), length);
            if (source.gcount() != length)
            {
                throw password_manager::verification_failure("密码文件被截断或读取出错");
            }
        }

        //向流中写入 length 个字节
        void write_all(std::ostream & target, std::byte const * const data, std::streamsize const length)
        {
            target.write(reinterpret_cast<char const *>(data), length);
            if (not target)
            {
                throw std::runtime_error("写入密码文件失败");
            }
        }

        //按小端序读取一个64位无符号整数
        std::uint64_t load_64_little_endian(std::byte const * const source) noexcept
        {
            std::uint64_t result = 0;
            for (std::size_t count = 0; count < 8; count++)
            {
                result |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(source[count])) << (8 * count);
            }
            return result;
        }

        //构造一条记录的附加认证数据：ID
        std::string record_associated_data(std::uint64_t const id)
        {
            std::string result(field_length, '\0');
            store_64_little_endian(reinterpret_cast<std::byte *>(result.data()), id);
            return result;
        }

        //把 sign 与 password 序列化成一条记录的载荷明文
        //格式：[sign_length 8][sign][password]，返回值中含有密码明文，用完必须清零
        std::string serialize_record(std::string const & sign, std::string const & content)
        {
            std::string result(field_length, '\0');
            try
            {
                store_64_little_endian(reinterpret_cast<std::byte *>(result.data()), static_cast<std::uint64_t>(sign.size()));
                result += sign;
                result += content;
            }
            catch (...)
            {
                secure_clear(result);
                throw;
            }
            return result;
        }

        //把字节数据转成十六进制字符串，用于生成不重复的临时文件名
        std::string hexadecimal(std::vector<std::byte> const & data)
        {
            char const digits[] = "0123456789abcdef";
            std::string result;
            result.reserve(data.size() * 2);
            for (auto const item : data)
            {
                unsigned int const value = std::to_integer<unsigned int>(item);
                result.push_back(digits[(value >> 4) & 0x0f]);
                result.push_back(digits[value & 0x0f]);
            }
            return result;
        }
    }

    //文件标识
    std::array<std::byte, 8> const password_manager::magic =
    {
        std::byte{'O'}, std::byte{'K'}, std::byte{'p'}, std::byte{'s'},
        std::byte{'P'}, std::byte{'M'}, std::byte{'S'}, std::byte{'1'}
    };
    //文件格式版本（当前库写出的版本）
    std::uint32_t const password_manager::version = 2;
    //支持的最小/最大版本（读文件时允许的范围）
    std::uint32_t const password_manager::supported_min_version = 1;
    std::uint32_t const password_manager::supported_max_version = 2;
    //V2 文件头末尾 record_count 字段的字节数
    std::streamoff const password_manager::record_count_length = 8;

    //辅助：根据版本返回文件头字节数
    std::streamoff password_manager::header_length_for(std::uint32_t const file_version) noexcept
    {
        //magic(8) + version(4) + salt(16) + iterations(4) + verifier(32) + data_key(60) = 124
        std::streamoff constexpr v1_base = 8 + 4 + 16 + 4 + 32 + 60;
        if (file_version >= 2)
        {
            return v1_base + record_count_length;
        }
        return v1_base;
    }
    //新建文件头字节数 = V2 头长度
    std::streamoff const password_manager::header_length = header_length_for(version);
    //PBKDF2 的迭代次数
    std::uint32_t const password_manager::default_iterations = 600000;
    //PBKDF2 迭代次数的上限：10^8 次在现代 CPU 上约 3-5 秒，足以抵御 DoS
    std::uint32_t const password_manager::max_iterations = 100000000;
    //验证器的 nonce 字节数
    std::streamoff const password_manager::verifier_nonce_length = 12;
    //验证器字段的总字节数：nonce 加密文加 tag
    std::streamoff const password_manager::verifier_ciphertext_length = static_cast<std::streamoff>(verifier_plaintext_length) + aead_overhead;
    //数据密钥的 nonce 字节数
    std::streamoff const password_manager::data_key_nonce_length = 12;
    //数据密钥字段的总字节数：nonce 加密文加 tag
    std::streamoff const password_manager::data_key_ciphertext_length = static_cast<std::streamoff>(data_key_plaintext_length) + aead_overhead;
    //长度字段的字节数
    std::streamoff const password_manager::length_field_length = static_cast<std::streamoff>(field_length);

    /*
    password_manager::TYPE_record_position
    */

    password_manager::TYPE_record_position::TYPE_record_position() noexcept
        : begin(0)
        , payload_begin(0)
        , payload_length(0)
    {
    }

    password_manager::TYPE_record_position::~TYPE_record_position() noexcept = default;

    password_manager::TYPE_record_position::TYPE_record_position(TYPE_record_position const & origin)
        : begin(origin.begin)
        , payload_begin(origin.payload_begin)
        , payload_length(origin.payload_length)
    {
    }

    void password_manager::TYPE_record_position::operator =(TYPE_record_position const & origin)
    {
        if (this != std::addressof(origin))
        {
            this->begin = origin.begin;
            this->payload_begin = origin.payload_begin;
            this->payload_length = origin.payload_length;
        }
    }

    password_manager::TYPE_record_position::TYPE_record_position(TYPE_record_position && origin) noexcept
        : begin(origin.begin)
        , payload_begin(origin.payload_begin)
        , payload_length(origin.payload_length)
    {
        origin.begin = 0;
        origin.payload_begin = 0;
        origin.payload_length = 0;
    }

    void password_manager::TYPE_record_position::operator =(TYPE_record_position && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->begin = origin.begin;
            this->payload_begin = origin.payload_begin;
            this->payload_length = origin.payload_length;
            origin.begin = 0;
            origin.payload_begin = 0;
            origin.payload_length = 0;
        }
    }

    /*
    password_manager::TYPE_stream_guard
    */

    password_manager::TYPE_stream_guard::TYPE_stream_guard(std::fstream & stream)
        : MEMBER_stream(stream)
        , MEMBER_position(stream.tellg())
        , MEMBER_released(false)
    {
        if (MEMBER_position == std::streampos(-1))
        {
            MEMBER_position = std::streampos(0);
        }
    }

    password_manager::TYPE_stream_guard::~TYPE_stream_guard() noexcept
    {
        if (not this->MEMBER_released)
        {
            this->MEMBER_stream.clear();
            this->MEMBER_stream.seekg(this->MEMBER_position);
        }
    }

    void password_manager::TYPE_stream_guard::release() noexcept
    {
        this->MEMBER_released = true;
    }

    /*
    password_manager::TYPE_temporary_file
    */

    password_manager::TYPE_temporary_file::TYPE_temporary_file() noexcept
        : MEMBER_path()
        , MEMBER_committed(true)
    {
    }

    password_manager::TYPE_temporary_file::TYPE_temporary_file(std::filesystem::path const & path)
        : MEMBER_path(path)
        , MEMBER_committed(false)
    {
    }

    password_manager::TYPE_temporary_file::~TYPE_temporary_file() noexcept
    {
        if (not this->MEMBER_committed && not this->MEMBER_path.empty())
        {
            std::error_code error;
            std::filesystem::remove(this->MEMBER_path, error);
        }
    }

    std::filesystem::path const & password_manager::TYPE_temporary_file::path() const noexcept
    {
        return this->MEMBER_path;
    }

    void password_manager::TYPE_temporary_file::commit() noexcept
    {
        this->MEMBER_committed = true;
    }

    /*
    password_manager 的构造与析构
    */

    password_manager::password_manager(password const & main_password, std::filesystem::path const & file)
        : MEMBER_file()
        , MEMBER_path(file)
        , MEMBER_file_version(version)
        , MEMBER_master_key()
        , MEMBER_salt()
        , MEMBER_iterations(default_iterations)
        , MEMBER_record_count(0)
        , MEMBER_index()
    {
        std::error_code error;
        bool const existed = std::filesystem::exists(file, error);
        if (error)
        {
            throw std::runtime_error("无法访问密码文件：" + error.message());
        }

        //只有不存在的文件才视为全新的文件
        //本对象写出的文件至少包含完整的文件头，因此已存在却短于 V1 最小头长度（含长度为0）
        //只可能是被外部截断或篡改，按完整性破坏报告
        bool create_new = not existed;
        if (existed)
        {
            std::uintmax_t const file_size = std::filesystem::file_size(file, error);
            if (error)
            {
                throw std::runtime_error("无法读取密码文件的大小：" + error.message());
            }
            if (file_size < static_cast<std::uintmax_t>(header_length_for(supported_min_version)))
            {
                throw verification_failure("密码文件被截断：缺少完整的文件头");
            }
        }

        if (create_new)
        {
            MEMBER_salt = random_bytes(salt_length);
            MEMBER_iterations = default_iterations;
            MEMBER_master_key = INNER_derive_key(main_password, MEMBER_salt, MEMBER_iterations);

            MEMBER_file.open(file, std::ios::in | std::ios::out | std::ios::binary | std::ios::trunc);
            if (not MEMBER_file.is_open())
            {
                throw std::runtime_error("无法创建密码文件");
            }
            try
            {
                this->INNER_create();
            }
            catch (...)
            {
                //创建失败时删除半成品文件，恢复到构造之前的状态
                MEMBER_file.close();
                std::error_code remove_error;
                std::filesystem::remove(file, remove_error);
                throw;
            }
            return;
        }

        MEMBER_file.open(file, std::ios::in | std::ios::out | std::ios::binary);
        if (not MEMBER_file.is_open())
        {
            throw std::runtime_error("无法打开密码文件");
        }

        //先读出盐值与迭代次数，才能派生主密钥并校验文件头
        try
        {
            MEMBER_file.seekg(std::streamoff(8 + 4), std::ios::beg);
            if (not MEMBER_file)
            {
                throw verification_failure("密码文件被截断：缺少文件头");
            }
            MEMBER_salt.resize(salt_length);
            read_all(MEMBER_file, MEMBER_salt.data(), static_cast<std::streamsize>(salt_length));
            std::array<std::byte, 4> buffer{};
            read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(buffer.size()));
            std::uint32_t const loaded_iterations = load_32_little_endian(buffer.data());
            if (loaded_iterations == 0 or loaded_iterations > max_iterations)
            {
                throw verification_failure("密码文件头中的迭代次数超出允许范围");
            }
            MEMBER_iterations = loaded_iterations;
        }
        catch (...)
        {
            MEMBER_file.close();
            throw;
        }

        MEMBER_master_key = INNER_derive_key(main_password, MEMBER_salt, MEMBER_iterations);
        this->INNER_read_header();
        this->INNER_build_index();
    }

    password_manager::~password_manager() noexcept
    {
        if (MEMBER_file.is_open())
        {
            MEMBER_file.close();
        }
    }

    /*
    password_manager 的私有成员
    */

    chacha20_poly1305_encryptor::key_type password_manager::INNER_derive_key
    (
        password const & main_password,
        std::vector<std::byte> const & salt,
        std::uint32_t const iterations
    )
    {
        //派生结果先放在局部数组中，构造出密钥后立即清零
        std::array<std::byte, chacha20_poly1305_encryptor::key_type::byte_length> derived = pbkdf2_hmac_sha256
        (
            reinterpret_cast<std::byte const *>(main_password.MEMBER_content.data()),
            main_password.MEMBER_content.size(),
            salt.data(),
            salt.size(),
            iterations
        );
        try
        {
            chacha20_poly1305_encryptor::key_type const result(derived);
            secure_zero(derived.data(), derived.size());
            return result;
        }
        catch (...)
        {
            secure_zero(derived.data(), derived.size());
            throw;
        }
    }

    std::streamoff password_manager::INNER_records_begin() const
    {
        return header_length_for(MEMBER_file_version);
    }

    void password_manager::INNER_create()
    {
        //全新的数据密钥，只在此处生成并立即以密文形式写入文件头
        chacha20_poly1305_encryptor::key_type const data_key;
        this->INNER_write_header(MEMBER_file, data_key);
        MEMBER_file.flush();
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法写入新建的密码文件");
        }
        MEMBER_index.clear();
    }

    void password_manager::INNER_write_header(std::fstream & target, chacha20_poly1305_encryptor::key_type const & data_key) const
    {
        target.clear();
        target.seekp(0, std::ios::beg);
        if (not target)
        {
            throw std::runtime_error("无法定位到密码文件头");
        }

        write_all(target, magic.data(), static_cast<std::streamsize>(magic.size()));

        std::array<std::byte, 4> buffer{};
        store_32_little_endian(buffer.data(), version);
        write_all(target, buffer.data(), static_cast<std::streamsize>(buffer.size()));

        write_all(target, MEMBER_salt.data(), static_cast<std::streamsize>(MEMBER_salt.size()));

        store_32_little_endian(buffer.data(), MEMBER_iterations);
        write_all(target, buffer.data(), static_cast<std::streamsize>(buffer.size()));

        //构造完整 header AAD：文件头里的所有静态字段都会被认证保护
        std::string const full_aad = make_full_header_aad
        (
            magic,
            version,
            MEMBER_salt,
            MEMBER_iterations,
            MEMBER_record_count
        );

        chacha20_poly1305_encryptor const encryptor(MEMBER_master_key);

        //验证器：加密一个固定常量
        chacha20_poly1305_encryptor::plaintext const verifier_plaintext(std::vector<std::byte>(verifier_value.begin(), verifier_value.end()));
        chacha20_poly1305_encryptor::ciphertext const verifier_ciphertext = encryptor.encrypt(verifier_plaintext, full_aad);
        if (verifier_ciphertext.size() != static_cast<std::size_t>(verifier_ciphertext_length))
        {
            throw std::runtime_error("验证器的密文长度异常");
        }
        write_all(target, verifier_ciphertext.data().data(), static_cast<std::streamsize>(verifier_ciphertext.size()));

        //数据密钥：明文是密钥本身，写入前必须先用主密钥加密
        std::vector<std::byte> key_buffer(data_key.data().begin(), data_key.data().end());
        try
        {
            chacha20_poly1305_encryptor::ciphertext const data_key_ciphertext = encryptor.encrypt(chacha20_poly1305_encryptor::plaintext(key_buffer), full_aad);
            secure_clear(key_buffer);
            if (data_key_ciphertext.size() != static_cast<std::size_t>(data_key_ciphertext_length))
            {
                throw std::runtime_error("数据密钥的密文长度异常");
            }
            write_all(target, data_key_ciphertext.data().data(), static_cast<std::streamsize>(data_key_ciphertext.size()));
        }
        catch (...)
        {
            secure_clear(key_buffer);
            throw;
        }

        //V2 格式末尾写 record_count（8 字节小端）
        std::array<std::byte, 8> big_buffer{};
        store_64_little_endian(big_buffer.data(), MEMBER_record_count);
        write_all(target, big_buffer.data(), static_cast<std::streamsize>(big_buffer.size()));
    }

    void password_manager::INNER_read_header()
    {
        static constexpr std::streamoff verifier_offset = 8 + 4 + 16 + 4;      // 32
        static constexpr std::streamoff data_key_offset = verifier_offset + 32; // 64

        TYPE_stream_guard guard(MEMBER_file);
        MEMBER_file.clear();
        MEMBER_file.seekg(0, std::ios::beg);
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法读取密码文件头");
        }

        // 1. magic
        std::array<std::byte, 8> file_magic{};
        read_all(MEMBER_file, file_magic.data(), static_cast<std::streamsize>(file_magic.size()));
        if (not constant_time_equal(file_magic.data(), magic.data(), magic.size()))
        {
            throw verification_failure("这不是本库创建的密码文件：文件标识不匹配");
        }

        // 2. version
        std::array<std::byte, 4> buffer{};
        read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(buffer.size()));
        std::uint32_t const file_version = load_32_little_endian(buffer.data());
        if (file_version < supported_min_version or file_version > supported_max_version)
        {
            throw std::runtime_error("不支持的密码文件格式版本");
        }
        MEMBER_file_version = file_version;

        // 3. salt
        MEMBER_salt.resize(salt_length);
        read_all(MEMBER_file, MEMBER_salt.data(), static_cast<std::streamsize>(salt_length));

        // 4. iterations
        read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(buffer.size()));
        std::uint32_t const iterations = load_32_little_endian(buffer.data());
        if (iterations == 0 or iterations > max_iterations)
        {
            throw verification_failure("密码文件头中的迭代次数超出允许范围");
        }
        MEMBER_iterations = iterations;

        // 5. (V2 only) 先读 record_count——它在 data_key 之后，而 AAD 解密 verifier/data_key 都需要它
        std::uint64_t loaded_record_count = 0;
        if (file_version >= 2)
        {
            MEMBER_file.clear();
            MEMBER_file.seekg(std::streampos(header_length_for(file_version) - record_count_length), std::ios::beg);
            if (not MEMBER_file)
            {
                throw verification_failure("密码文件被截断：缺少 record_count 字段");
            }
            std::array<std::byte, 8> big_buffer{};
            read_all(MEMBER_file, big_buffer.data(), static_cast<std::streamsize>(big_buffer.size()));
            loaded_record_count = load_64_little_endian(big_buffer.data());
            MEMBER_record_count = loaded_record_count;
        }

        // 6. 拼 AAD（V1 用固定字符串；V2 用完整 header 字段）
        std::string aad;
        if (file_version >= 2)
        {
            aad = make_full_header_aad(magic, file_version, MEMBER_salt, MEMBER_iterations, loaded_record_count);
        }
        else
        {
            aad = "OKps.verifier";
        }

        chacha20_poly1305_encryptor const encryptor(MEMBER_master_key);

        // 7. 读并解密 verifier（起始位置 = 32）
        MEMBER_file.clear();
        MEMBER_file.seekg(std::streampos(verifier_offset), std::ios::beg);
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法定位到验证器字段");
        }
        chacha20_poly1305_encryptor::ciphertext const verifier_ciphertext(MEMBER_file, static_cast<std::streamsize>(verifier_ciphertext_length));
        chacha20_poly1305_encryptor::plaintext verifier_plaintext;
        try
        {
            verifier_plaintext = encryptor.decrypt(verifier_ciphertext, aad);
        }
        catch (std::runtime_error const &)
        {
            throw std::runtime_error("主密码错误或文件头已损坏");
        }
        if (verifier_plaintext.size() != verifier_value.size() or
            not constant_time_equal(verifier_plaintext.data().data(), verifier_value.data(), verifier_value.size()))
        {
            throw std::runtime_error("主密码错误或文件头已损坏");
        }

        // 8. 读并解密 data_key（起始位置 = 64）
        MEMBER_file.clear();
        MEMBER_file.seekg(std::streampos(data_key_offset), std::ios::beg);
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法定位到数据密钥字段");
        }
        chacha20_poly1305_encryptor::ciphertext const data_key_ciphertext(MEMBER_file, static_cast<std::streamsize>(data_key_ciphertext_length));
        chacha20_poly1305_encryptor::plaintext data_key_plaintext;
        try
        {
            if (file_version >= 2)
            {
                //V2 verifier 和 data_key 用同一个 full header AAD
                data_key_plaintext = encryptor.decrypt(data_key_ciphertext, aad);
            }
            else
            {
                //V1 data_key 用不同的固定字符串 AAD
                data_key_plaintext = encryptor.decrypt(data_key_ciphertext, std::string("OKps.data_key"));
            }
        }
        catch (std::runtime_error const &)
        {
            throw verification_failure("密码文件头中的数据密钥已损坏");
        }
        if (data_key_plaintext.size() != data_key_plaintext_length)
        {
            throw verification_failure("密码文件头中的数据密钥已损坏");
        }
    }

    chacha20_poly1305_encryptor::key_type password_manager::INNER_read_data_key() const
    {
        static constexpr std::streamoff data_key_offset = 8 + 4 + 16 + 4 + 32; // 64

        TYPE_stream_guard guard(MEMBER_file);
        MEMBER_file.clear();
        MEMBER_file.seekg(std::streampos(data_key_offset), std::ios::beg);
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法定位到文件头中的数据密钥");
        }

        chacha20_poly1305_encryptor::plaintext decrypted;
        try
        {
            chacha20_poly1305_encryptor::ciphertext const encrypted(MEMBER_file, static_cast<std::streamsize>(data_key_ciphertext_length));
            chacha20_poly1305_encryptor const encryptor(MEMBER_master_key);

            //根据文件版本拼 AAD（与 INNER_read_header 一致）
            std::string aad;
            if (MEMBER_file_version >= 2)
            {
                std::uint64_t record_count = MEMBER_record_count;
                //如果此函数被独立调用（理论上不会，但防御一下），从文件末尾读 record_count
                if (record_count == 0)
                {
                    //seek 到 record_count 字段位置
                    MEMBER_file.clear();
                    MEMBER_file.seekg(std::streampos(header_length_for(MEMBER_file_version) - record_count_length), std::ios::beg);
                    std::array<std::byte, 8> big_buffer{};
                    read_all(MEMBER_file, big_buffer.data(), static_cast<std::streamsize>(big_buffer.size()));
                    record_count = load_64_little_endian(big_buffer.data());
                }
                aad = make_full_header_aad(magic, MEMBER_file_version, MEMBER_salt, MEMBER_iterations, record_count);
            }
            else
            {
                aad = "OKps.data_key";
            }

            //回到 data_key 起始位置
            MEMBER_file.clear();
            MEMBER_file.seekg(std::streampos(data_key_offset), std::ios::beg);
            decrypted = encryptor.decrypt(encrypted, aad);
        }
        catch (std::runtime_error const &)
        {
            throw verification_failure("文件头中的数据密钥无法通过完整性校验");
        }
        if (decrypted.size() != data_key_plaintext_length)
        {
            throw verification_failure("文件头中的数据密钥长度不正确");
        }

        std::array<std::byte, chacha20_poly1305_encryptor::key_type::byte_length> bytes{};
        std::copy(decrypted.data().begin(), decrypted.data().end(), bytes.begin());
        try
        {
            chacha20_poly1305_encryptor::key_type const result(bytes);
            secure_zero(bytes.data(), bytes.size());
            return result;
        }
        catch (...)
        {
            secure_zero(bytes.data(), bytes.size());
            throw;
        }
    }

    std::optional<password_manager::TYPE_record_position> password_manager::INNER_locate(id_type const id) const
    {
        std::map<id_type, std::streampos>::const_iterator const iterator = MEMBER_index.find(id);
        if (iterator == MEMBER_index.end())
        {
            return std::nullopt;
        }

        TYPE_record_position result;
        result.begin = static_cast<std::streamoff>(iterator->second);

        TYPE_stream_guard guard(MEMBER_file);
        MEMBER_file.clear();
        MEMBER_file.seekg(std::streampos(result.begin));
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法定位到记录");
        }

        std::array<std::byte, field_length> buffer{};
        read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(field_length));
        id_type const disk_id = static_cast<id_type>(load_64_little_endian(buffer.data()));
        if (disk_id != iterator->first)
        {
            throw verification_failure("内存索引与磁盘记录不匹配：磁盘上的 ID 与索引不符");
        }
        read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(field_length));
        std::uint64_t const payload_length_value = load_64_little_endian(buffer.data());
        if (payload_length_value > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max()))
        {
            throw verification_failure("记录中的载荷长度非法");
        }
        if (payload_length_value < static_cast<std::uint64_t>(aead_overhead) + field_length)
        {
            throw verification_failure("记录中的载荷长度非法");
        }

        result.payload_begin = result.begin + static_cast<std::streamoff>(field_length) * 2;
        result.payload_length = static_cast<std::streamoff>(payload_length_value);
        return result;
    }

    void password_manager::INNER_build_index()
    {
        TYPE_stream_guard guard(MEMBER_file);
        MEMBER_file.clear();
        MEMBER_file.seekg(0, std::ios::end);
        if (not MEMBER_file)
        {
            throw std::runtime_error("无法确定密码文件的大小");
        }
        std::streamoff const file_end = static_cast<std::streamoff>(MEMBER_file.tellg());

        std::streamoff const records_begin = this->INNER_records_begin();
        if (file_end < records_begin)
        {
            throw verification_failure("密码文件被截断：缺少文件头");
        }

        std::map<id_type, std::streampos> index;
        std::array<std::byte, field_length> buffer{};
        std::streamoff position = records_begin;
        while (position < file_end)
        {
            std::streamoff const remaining = file_end - position;
            if (remaining < static_cast<std::streamoff>(field_length) * 2)
            {
                throw verification_failure("密码文件损坏：记录不完整");
            }

            MEMBER_file.clear();
            MEMBER_file.seekg(std::streampos(position));
            if (not MEMBER_file)
            {
                throw std::runtime_error("无法定位到记录");
            }

            read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(field_length));
            id_type const id = static_cast<id_type>(load_64_little_endian(buffer.data()));

            read_all(MEMBER_file, buffer.data(), static_cast<std::streamsize>(field_length));
            std::uint64_t const payload_length = load_64_little_endian(buffer.data());
            std::streamoff const maximum_payload_length = remaining - static_cast<std::streamoff>(field_length) * 2;
            if (payload_length > static_cast<std::uint64_t>(maximum_payload_length))
            {
                throw verification_failure("密码文件损坏：载荷长度越界");
            }
            if (payload_length < static_cast<std::uint64_t>(aead_overhead) + field_length)
            {
                throw verification_failure("密码文件损坏：载荷长度非法");
            }

            if (not index.emplace(id, std::streampos(position)).second)
            {
                throw verification_failure("密码文件损坏：ID 重复");
            }

            position += static_cast<std::streamoff>(field_length) * 2 + static_cast<std::streamoff>(payload_length);
        }

        //V2 格式：扫描完所有记录后，必须与 header 里声明的 record_count 精确匹配。
        //这样攻击者截断文件或删除完整记录都会被检出。
        if (MEMBER_file_version >= 2 and static_cast<std::uint64_t>(index.size()) != MEMBER_record_count)
        {
            throw verification_failure("密码文件损坏：实际记录数与声明的记录数不符（可能被截断或删除了部分记录）");
        }

        MEMBER_index.swap(index);
    }

    void password_manager::INNER_rewrite(id_type const id, entry const * const target)
    {
        //旧的数据密钥只在此次调用内存在，用完随对象析构清零
        chacha20_poly1305_encryptor::key_type const old_data_key = this->INNER_read_data_key();
        //新的数据密钥，每次写入都重新随机生成
        chacha20_poly1305_encryptor::key_type const new_data_key;

        std::filesystem::path temporary_path = MEMBER_path;
        temporary_path += ".tmp";
        temporary_path += hexadecimal(random_bytes(8));
        TYPE_temporary_file temporary_file(temporary_path);

        std::fstream output(temporary_path, std::ios::out | std::ios::binary | std::ios::trunc);
        if (not output.is_open())
        {
            throw std::runtime_error("无法创建临时文件");
        }

        //新索引与临时文件的写入同步构建，全部成功后才替换旧索引
        std::map<id_type, std::streampos> index;
        std::streamoff position = header_length_for(MEMBER_file_version);
        std::array<std::byte, field_length> buffer{};

        //V2 header 末尾写 record_count（由 AAD 认证保护）
        //在写头之前就知道最终 count：根据操作类型和旧索引大小推算
        {
            bool const id_exists = (MEMBER_index.find(id) != MEMBER_index.end());
            std::uint64_t final_count = MEMBER_index.size();
            if (target != nullptr and not id_exists)
            {
                final_count += 1; //新增
            }
            else if (target == nullptr and id_exists)
            {
                final_count -= 1; //删除
            }
            //change 或 create(id=0) 情况下大小不变
            MEMBER_record_count = final_count;
        }
        this->INNER_write_header(output, new_data_key);

        chacha20_poly1305_encryptor const old_encryptor(old_data_key);
        chacha20_poly1305_encryptor const new_encryptor(new_data_key);

        auto const write_record = [&](id_type const record_id, std::string const & sign, password const & content) -> void
        {
            //载荷明文是 sign 与 password，加密后立即清零
            std::string payload = serialize_record(sign, content.content());
            chacha20_poly1305_encryptor::ciphertext encrypted;
            try
            {
                encrypted = new_encryptor.encrypt(chacha20_poly1305_encryptor::plaintext(payload), record_associated_data(record_id));
                secure_clear(payload);
            }
            catch (...)
            {
                secure_clear(payload);
                throw;
            }

            index.emplace(record_id, std::streampos(position));

            store_64_little_endian(buffer.data(), static_cast<std::uint64_t>(record_id));
            write_all(output, buffer.data(), static_cast<std::streamsize>(field_length));
            store_64_little_endian(buffer.data(), static_cast<std::uint64_t>(encrypted.size()));
            write_all(output, buffer.data(), static_cast<std::streamsize>(field_length));
            write_all(output, encrypted.data().data(), static_cast<std::streamsize>(encrypted.size()));

            position += static_cast<std::streamoff>(field_length) * 2 + static_cast<std::streamoff>(encrypted.size());
        };

        for (auto const & item : MEMBER_index)
        {
            id_type const current_id = item.first;
            if (current_id == id)
            {
                if (target != nullptr)
                {
                    write_record(current_id, target->MEMBER_sign, target->MEMBER_password);
                }
                //target 为空表示删除，跳过即可
                continue;
            }

            std::optional<TYPE_record_position> const location = this->INNER_locate(current_id);
            if (not location.has_value())
            {
                throw verification_failure("索引与文件不一致：无法定位记录");
            }

            //明文只在 decrypted 的生命周期内存在
            chacha20_poly1305_encryptor::plaintext decrypted;
            try
            {
                TYPE_stream_guard guard(MEMBER_file);
                MEMBER_file.clear();
                MEMBER_file.seekg(std::streampos(location->payload_begin));
                if (not MEMBER_file)
                {
                    throw std::runtime_error("无法定位到记录");
                }
                chacha20_poly1305_encryptor::ciphertext const encrypted(MEMBER_file, static_cast<std::streamsize>(location->payload_length));
                decrypted = old_encryptor.decrypt(encrypted, record_associated_data(current_id));
            }
            catch (std::runtime_error const &)
            {
                throw verification_failure("记录无法通过完整性校验");
            }

            std::vector<std::byte> const & bytes = decrypted.data();
            if (bytes.size() < field_length)
            {
                throw verification_failure("记录载荷已损坏");
            }
            std::uint64_t const sign_length = load_64_little_endian(bytes.data());
            if (sign_length > bytes.size() - field_length)
            {
                throw verification_failure("记录载荷已损坏");
            }
            std::size_t const sign_size = static_cast<std::size_t>(sign_length);

            std::string sign(reinterpret_cast<char const *>(bytes.data()) + field_length, sign_size);
            password content;
            content.MEMBER_content.assign
            (
                reinterpret_cast<char const *>(bytes.data()) + field_length + sign_size,
                bytes.size() - field_length - sign_size
            );
            try
            {
                write_record(current_id, sign, content);
            }
            catch (...)
            {
                secure_clear(sign);
                throw;
            }
            secure_clear(sign);
        }

        //新条目：原索引中不存在，追加到末尾
        if (target != nullptr && MEMBER_index.find(target->MEMBER_id) == MEMBER_index.end())
        {
            write_record(target->MEMBER_id, target->MEMBER_sign, target->MEMBER_password);
        }

        output.flush();
        if (not output)
        {
            throw std::runtime_error("写入临时文件失败");
        }
        output.close();
        if (output.fail())
        {
            throw std::runtime_error("关闭临时文件失败");
        }

        MEMBER_file.clear();
        MEMBER_file.close();

        std::error_code error;
        std::filesystem::rename(temporary_path, MEMBER_path, error);
        if (error)
        {
            //替换失败时把流重新打开，文件与索引都保持原样
            MEMBER_file.clear();
            MEMBER_file.open(MEMBER_path, std::ios::in | std::ios::out | std::ios::binary);
            throw std::runtime_error("无法替换密码文件：" + error.message());
        }

        //rename 成功 = 事务提交点。一旦磁盘上的文件被替换，内存中的索引必须立即交换，
        //然后才能继续。这一步之后，文件与索引无论如何都是新状态，不能再回退。
        temporary_file.commit();
        MEMBER_index.swap(index);

        //让文件流跟上新版本。这一步失败不影响提交事实，因为磁盘文件和内存索引都已是新状态，
        //但意味着调用方当前无法继续执行需要读写文件的操作。
        MEMBER_file.clear();
        MEMBER_file.open(MEMBER_path, std::ios::in | std::ios::out | std::ios::binary);
        if (not MEMBER_file.is_open())
        {
            throw std::runtime_error("密码文件已成功更新，但无法重新打开文件流");
        }
    }

    /*
    password_manager 的公开成员
    */

    std::optional<password_manager::entry> password_manager::find(id_type const id) const
    {
        std::optional<TYPE_record_position> const location = this->INNER_locate(id);
        if (not location.has_value())
        {
            return std::nullopt;
        }

        chacha20_poly1305_encryptor::key_type const data_key = this->INNER_read_data_key();
        chacha20_poly1305_encryptor const encryptor(data_key);

        chacha20_poly1305_encryptor::plaintext decrypted;
        try
        {
            TYPE_stream_guard guard(MEMBER_file);
            MEMBER_file.clear();
            MEMBER_file.seekg(std::streampos(location->payload_begin));
            if (not MEMBER_file)
            {
                throw std::runtime_error("无法定位到记录");
            }
            chacha20_poly1305_encryptor::ciphertext const encrypted(MEMBER_file, static_cast<std::streamsize>(location->payload_length));
            decrypted = encryptor.decrypt(encrypted, record_associated_data(id));
        }
        catch (std::runtime_error const &)
        {
            throw verification_failure("记录无法通过完整性校验：文件可能已被篡改");
        }

        std::vector<std::byte> const & bytes = decrypted.data();
        if (bytes.size() < field_length)
        {
            throw verification_failure("记录载荷已损坏");
        }
        std::uint64_t const sign_length = load_64_little_endian(bytes.data());
        if (sign_length > bytes.size() - field_length)
        {
            throw verification_failure("记录载荷已损坏");
        }
        std::size_t const sign_size = static_cast<std::size_t>(sign_length);

        entry result;
        result.MEMBER_id = id;
        result.MEMBER_sign.assign(reinterpret_cast<char const *>(bytes.data()) + field_length, sign_size);
        result.MEMBER_password.MEMBER_content.assign
        (
            reinterpret_cast<char const *>(bytes.data()) + field_length + sign_size,
            bytes.size() - field_length - sign_size
        );
        return result;
    }

    bool password_manager::change(entry const & target)
    {
        if (MEMBER_index.find(target.MEMBER_id) == MEMBER_index.end())
        {
            return false;
        }
        this->INNER_rewrite(target.MEMBER_id, std::addressof(target));
        return true;
    }

    bool password_manager::create(entry const & target)
    {
        if (MEMBER_index.find(target.MEMBER_id) != MEMBER_index.end())
        {
            return false;
        }
        this->INNER_rewrite(target.MEMBER_id, std::addressof(target));
        return true;
    }

    std::optional<password_manager::entry> password_manager::find_change(entry const & target)
    {
        std::optional<entry> previous = this->find(target.MEMBER_id);
        this->INNER_rewrite(target.MEMBER_id, std::addressof(target));
        return previous;
    }

    bool password_manager::remove(id_type const id)
    {
        if (MEMBER_index.find(id) == MEMBER_index.end())
        {
            return false;
        }
        this->INNER_rewrite(id, nullptr);
        return true;
    }

    password_manager::id_type password_manager::generate_ID()
    {
        if (MEMBER_index.empty())
        {
            return 1;
        }
        id_type const maximum = MEMBER_index.rbegin()->first;
        if (maximum == std::numeric_limits<id_type>::max())
        {
            throw std::overflow_error("ID 空间已耗尽");
        }
        return maximum + 1;
    }

    /*
    password_manager::verification_failure
    */

    password_manager::verification_failure::verification_failure(std::string const & message)
        : std::runtime_error(message)
    {
    }

    password_manager::verification_failure::~verification_failure() noexcept = default;

    password_manager::verification_failure::verification_failure(verification_failure const & origin)
        : std::runtime_error(origin)
    {
    }

    void password_manager::verification_failure::operator =(verification_failure const & origin)
    {
        std::runtime_error::operator =(origin);
    }

    password_manager::verification_failure::verification_failure(verification_failure && origin) noexcept
        : std::runtime_error(std::move(origin))
    {
    }

    void password_manager::verification_failure::operator =(verification_failure && origin) noexcept
    {
        std::runtime_error::operator =(std::move(origin));
    }

    /*
    password_manager::entry
    */

    password_manager::entry::entry() noexcept
        : MEMBER_id(0)
        , MEMBER_sign()
        , MEMBER_password()
    {
    }

    password_manager::entry::entry(id_type const id, std::string const & sign, password const & content)
        : MEMBER_id(id)
        , MEMBER_sign(sign)
        , MEMBER_password()
    {
        //password 不可复制，因此从其明文重新构造一个
        MEMBER_password = password(content.content());
    }

    password_manager::entry::entry(id_type const id, std::string const & sign, password && content)
        : MEMBER_id(id)
        , MEMBER_sign(sign)
        , MEMBER_password(std::move(content))
    {
    }

    password_manager::entry::~entry() noexcept = default;

    password_manager::entry::entry(entry && origin) noexcept
        : MEMBER_id(origin.MEMBER_id)
        , MEMBER_sign(std::move(origin.MEMBER_sign))
        , MEMBER_password(std::move(origin.MEMBER_password))
    {
        origin.MEMBER_id = 0;
        origin.MEMBER_sign.clear();
    }

    void password_manager::entry::operator =(entry && origin) noexcept
    {
        if (this != std::addressof(origin))
        {
            this->MEMBER_id = origin.MEMBER_id;
            this->MEMBER_sign = std::move(origin.MEMBER_sign);
            this->MEMBER_password = std::move(origin.MEMBER_password);
            origin.MEMBER_id = 0;
            origin.MEMBER_sign.clear();
        }
    }

    password_manager::id_type password_manager::entry::id() const noexcept
    {
        return this->MEMBER_id;
    }

    std::string const & password_manager::entry::sign() const noexcept
    {
        return this->MEMBER_sign;
    }

    password const & password_manager::entry::content() const noexcept
    {
        return this->MEMBER_password;
    }

    password & password_manager::entry::content() noexcept
    {
        return this->MEMBER_password;
    }
}
