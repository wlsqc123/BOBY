#pragma once

// 맵 파일용 최소 JSON 파서 (C++14, 외부 의존성 없음)
// 지원: object, array, string(\" \\ \/ \b \f \n \r \t \uXXXX 의 ASCII 범위), number, true/false/null, // 주석은 미지원
// 오류는 "줄:칸" 위치와 함께 돌려준다.

#include <cstdlib>
#include <string>
#include <vector>

namespace mapdata
{
namespace json
{
struct Value
{
    enum class Type
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string text;
    std::vector<Value> items;       // Array
    std::vector<std::string> keys;  // Object (keys[i] -> values[i], 파일에 적힌 순서 유지)
    std::vector<Value> values;      // Object

    bool IsNull() const { return type == Type::Null; }
    bool IsNumber() const { return type == Type::Number; }
    bool IsString() const { return type == Type::String; }
    bool IsBool() const { return type == Type::Bool; }
    bool IsArray() const { return type == Type::Array; }
    bool IsObject() const { return type == Type::Object; }

    const Value *Find(const std::string &key) const
    {
        for (size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key)
                return &values[i];
        return nullptr;
    }
};

class Parser
{
public:
    static bool Parse(const std::string &text, Value &out, std::string &error)
    {
        Parser p(text);
        p.SkipSpace();
        if (!p.ParseValue(out, 0))
        {
            error = p.error_;
            return false;
        }
        p.SkipSpace();
        if (p.pos_ != p.text_.size())
        {
            p.Fail("unexpected text after the end of the document");
            error = p.error_;
            return false;
        }
        return true;
    }

private:
    explicit Parser(const std::string &text) : text_(text) {}

    bool Fail(const std::string &msg)
    {
        if (!error_.empty())
            return false;
        int line = 1, col = 1;
        for (size_t i = 0; i < pos_ && i < text_.size(); ++i)
        {
            if (text_[i] == '\n')
            {
                ++line;
                col = 1;
            }
            else
                ++col;
        }
        error_ = "json " + std::to_string(line) + ":" + std::to_string(col) + ": " + msg;
        return false;
    }

    void SkipSpace()
    {
        while (pos_ < text_.size() &&
               (text_[pos_] == ' ' || text_[pos_] == '\t' || text_[pos_] == '\n' || text_[pos_] == '\r'))
            ++pos_;
    }

    bool Consume(const char *word)
    {
        size_t n = 0;
        while (word[n])
            ++n;
        if (text_.compare(pos_, n, word) != 0)
            return false;
        pos_ += n;
        return true;
    }

    bool ParseValue(Value &out, int depth)
    {
        if (depth > 64)
            return Fail("nesting is too deep");
        if (pos_ >= text_.size())
            return Fail("unexpected end of document");
        const char c = text_[pos_];
        if (c == '{')
            return ParseObject(out, depth);
        if (c == '[')
            return ParseArray(out, depth);
        if (c == '"')
        {
            out.type = Value::Type::String;
            return ParseString(out.text);
        }
        if (c == '-' || (c >= '0' && c <= '9'))
            return ParseNumber(out);
        if (Consume("true"))
        {
            out.type = Value::Type::Bool;
            out.boolean = true;
            return true;
        }
        if (Consume("false"))
        {
            out.type = Value::Type::Bool;
            out.boolean = false;
            return true;
        }
        if (Consume("null"))
        {
            out.type = Value::Type::Null;
            return true;
        }
        return Fail(std::string("unexpected character '") + c + "'");
    }

    bool ParseObject(Value &out, int depth)
    {
        out.type = Value::Type::Object;
        ++pos_; // {
        SkipSpace();
        if (pos_ < text_.size() && text_[pos_] == '}')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            SkipSpace();
            if (pos_ >= text_.size() || text_[pos_] != '"')
                return Fail("expected a quoted key");
            std::string key;
            if (!ParseString(key))
                return false;
            if (out.Find(key))
                return Fail("duplicate key \"" + key + "\"");
            SkipSpace();
            if (pos_ >= text_.size() || text_[pos_] != ':')
                return Fail("expected ':' after key \"" + key + "\"");
            ++pos_;
            SkipSpace();
            Value v;
            if (!ParseValue(v, depth + 1))
                return false;
            out.keys.push_back(key);
            out.values.push_back(std::move(v));
            SkipSpace();
            if (pos_ < text_.size() && text_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (pos_ < text_.size() && text_[pos_] == '}')
            {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or '}' in object");
        }
    }

    bool ParseArray(Value &out, int depth)
    {
        out.type = Value::Type::Array;
        ++pos_; // [
        SkipSpace();
        if (pos_ < text_.size() && text_[pos_] == ']')
        {
            ++pos_;
            return true;
        }
        for (;;)
        {
            SkipSpace();
            Value v;
            if (!ParseValue(v, depth + 1))
                return false;
            out.items.push_back(std::move(v));
            SkipSpace();
            if (pos_ < text_.size() && text_[pos_] == ',')
            {
                ++pos_;
                continue;
            }
            if (pos_ < text_.size() && text_[pos_] == ']')
            {
                ++pos_;
                return true;
            }
            return Fail("expected ',' or ']' in array");
        }
    }

    bool ParseString(std::string &out)
    {
        ++pos_; // "
        while (pos_ < text_.size())
        {
            const char c = text_[pos_++];
            if (c == '"')
                return true;
            if (static_cast<unsigned char>(c) < 0x20)
                return Fail("control character in string");
            if (c != '\\')
            {
                out += c;
                continue;
            }
            if (pos_ >= text_.size())
                break;
            const char e = text_[pos_++];
            switch (e)
            {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u':
            {
                if (pos_ + 4 > text_.size())
                    return Fail("truncated \\u escape");
                unsigned code = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char h = text_[pos_++];
                    code <<= 4;
                    if (h >= '0' && h <= '9')
                        code |= static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f')
                        code |= static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F')
                        code |= static_cast<unsigned>(h - 'A' + 10);
                    else
                        return Fail("bad hex digit in \\u escape");
                }
                if (code > 0x7F)
                    return Fail("only ASCII \\u escapes are supported");
                out += static_cast<char>(code);
                break;
            }
            default:
                return Fail(std::string("unknown escape \\") + e);
            }
        }
        return Fail("unterminated string");
    }

    bool ParseNumber(Value &out)
    {
        const size_t start = pos_;
        if (text_[pos_] == '-')
            ++pos_;
        auto digits = [this]() {
            size_t n = 0;
            while (pos_ < text_.size() && text_[pos_] >= '0' && text_[pos_] <= '9')
            {
                ++pos_;
                ++n;
            }
            return n;
        };
        if (digits() == 0)
            return Fail("expected digits");
        if (pos_ < text_.size() && text_[pos_] == '.')
        {
            ++pos_;
            if (digits() == 0)
                return Fail("expected digits after '.'");
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E'))
        {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-'))
                ++pos_;
            if (digits() == 0)
                return Fail("expected exponent digits");
        }
        out.type = Value::Type::Number;
        out.number = std::strtod(text_.substr(start, pos_ - start).c_str(), nullptr);
        return true;
    }

    const std::string &text_;
    size_t pos_ = 0;
    std::string error_;
};
} // namespace json
} // namespace mapdata
