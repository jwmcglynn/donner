#include "donner/css/parser/RuleParser.h"

#include "donner/css/parser/details/ComponentValueParser.h"
#include "donner/css/parser/details/Tokenizer.h"

namespace donner::css::parser {

namespace {

enum class ListOfRulesFlags { None, TopLevel };

using details::consumeAtRule;
using details::ParseMode;

class RuleParserImpl {
public:
  RuleParserImpl(std::string_view str, RuleParser::SecurityStats* securityStats = nullptr)
      : tokenizer_(str), securityStats_(securityStats) {}

  std::vector<Rule> parseStylesheet() {
    return consumeListOfRules(tokenizer_, ListOfRulesFlags::TopLevel, securityStats_);
  }

  std::vector<Rule> parseListOfRules(ListOfRulesFlags flags) {
    return consumeListOfRules(tokenizer_, flags, securityStats_);
  }

  std::optional<Rule> parseRule() {
    std::optional<Rule> result;

    while (true) {
      Token token = tokenizer_.next();
      if (token.is<Token::Whitespace>()) {
        // While the next input token is a <whitespace-token>, consume the next input token.
        continue;
      } else if (details::isEndOfInput(token)) {
        // If the next input token is an <EOF-token>, return a syntax error.
        break;
      } else if (token.is<Token::AtKeyword>()) {
        // Otherwise, if the next input token is an <at-keyword-token>, consume an at-rule, and let
        // rule be the return value.
        auto atRule =
            consumeAtRule(tokenizer_, std::move(token.get<Token::AtKeyword>()), ParseMode::Keep);
        atRule.sourceOffset = token.offset();
        if (!atRule.name.equalsLowercase("charset")) {
          result = Rule(std::move(atRule));
          break;
        } else {
          return Rule(InvalidRule());
        }
      } else {
        // Otherwise, consume a qualified rule and let rule be the return value. If nothing was
        // returned, return a syntax error.
        if (auto maybeQualifiedRule = consumeQualifiedRule(tokenizer_, std::move(token))) {
          result = Rule(std::move(maybeQualifiedRule.value()));
          break;
        } else {
          return Rule(InvalidRule());
        }
      }
    }

    if (!result) {
      return std::nullopt;
    }

    while (true) {
      Token token = tokenizer_.next();
      if (token.is<Token::Whitespace>()) {
        // While the next input token is a <whitespace-token>, consume the next input token.
        continue;
      } else if (details::isEndOfInput(token)) {
        // If the next input token is an <EOF-token>, return rule. Otherwise, return a syntax
        // error.
        return std::move(result.value());
      } else {
        return Rule(InvalidRule(InvalidRule::Type::ExtraInput));
      }
    }
  }

  /// Remove a @charset token following the guidelines at
  /// https://www.w3.org/TR/css-syntax-3/#determine-the-fallback-encoding
  static std::string_view maybeRemoveCharset(std::string_view str) {
    using namespace std::literals;

    constexpr std::string_view kCharsetStart = "@charset \""sv;
    if (!str.starts_with(kCharsetStart)) {
      return str;
    }

    const size_t charsetRegion = std::min(str.size(), size_t(1024));
    for (size_t i = kCharsetStart.size(); i < charsetRegion; ++i) {
      if (str.substr(i).starts_with("\";")) {
        return str.substr(i + 2);
      } else if (str[i] == 0x22 || static_cast<uint8_t>(str[i]) > 0x7F) {
        break;
      }
    }

    return str;
  }

  /// Consume a list of rules, per https://www.w3.org/TR/css-syntax-3/#consume-list-of-rules
  static std::vector<Rule> consumeListOfRules(details::Tokenizer& tokenizer, ListOfRulesFlags flags,
                                              RuleParser::SecurityStats* securityStats = nullptr) {
    std::vector<Rule> result;
    details::ComponentValueParsingBudget aggregateBudget;

    while (!tokenizer.isEOF()) {
      if (result.size() >= RuleParser::kMaximumRules) {
        if (securityStats != nullptr) {
          securityStats->rejected = true;
        }
        break;
      }
      Token token = tokenizer.next();
      if (token.is<Token::Whitespace>() || details::isEndOfInput(token)) {
        // <whitespace-token>: Do nothing.
        continue;
      } else if (token.is<Token::CDO>() || token.is<Token::CDC>()) {
        if (flags == ListOfRulesFlags::TopLevel) {
          // If the top-level flag is set, do nothing.
          continue;
        } else {
          // Otherwise, reconsume the current input token. Consume a qualified rule. If anything is
          // returned, append it to the list of rules.
          if (auto maybeQualifiedRule =
                  consumeQualifiedRule(tokenizer, std::move(token), &aggregateBudget)) {
            result.emplace_back(std::move(maybeQualifiedRule.value()));
          } else {
            result.emplace_back(InvalidRule());
          }
        }
      } else if (token.is<Token::AtKeyword>()) {
        // <at-keyword-token>: Reconsume the current input token. Consume an at-rule, and append the
        // returned value to the list of rules.
        auto atRule = consumeAtRule(tokenizer, std::move(token.get<Token::AtKeyword>()),
                                    ParseMode::Keep, &aggregateBudget);
        atRule.sourceOffset = token.offset();
        if (!atRule.name.equalsLowercase("charset")) {
          result.emplace_back(std::move(atRule));
        } else {
          result.emplace_back(InvalidRule());
        }
      } else {
        // anything else: Reconsume the current input token. Consume a qualified rule. If anything
        // is returned, append it to the list of rules.
        if (auto maybeQualifiedRule =
                consumeQualifiedRule(tokenizer, std::move(token), &aggregateBudget)) {
          result.emplace_back(std::move(maybeQualifiedRule.value()));
        } else {
          result.emplace_back(InvalidRule());
        }
      }
      if (aggregateBudget.resourceLimitExceeded()) {
        if (securityStats != nullptr) {
          securityStats->rejected = true;
        }
        break;
      }
    }

    if (securityStats != nullptr) {
      securityStats->rules = result.size();
      securityStats->componentValues = aggregateBudget.componentValues();
    }
    return result;
  }

  static std::optional<QualifiedRule> consumeQualifiedRule(
      details::Tokenizer& tokenizer, Token&& firstToken,
      details::ComponentValueParsingBudget* aggregateBudget = nullptr) {
    std::vector<ComponentValue> prelude;
    details::ComponentValueParsingContext parsingContext(aggregateBudget);
    Token token = std::move(firstToken);

    while (true) {
      if (details::isEndOfInput(token)) {
        // <EOF-token>: This is a parse error. Return nothing.
        return std::nullopt;
      } else if (token.is<Token::CurlyBracket>()) {
        // <{-token>: Consume a simple block and assign it to the qualified rule's block. Return the
        // qualified rule.
        return QualifiedRule(
            std::move(prelude),
            consumeSimpleBlock(tokenizer, std::move(token), ParseMode::Keep, parsingContext));
      } else {
        // anything else: Reconsume the current input token. Consume a component value. Append the
        // returned value to the qualified rule's prelude.
        auto component =
            consumeComponentValue(tokenizer, std::move(token), ParseMode::Keep, parsingContext);
        if (!parsingContext.resourceLimitExceeded()) {
          prelude.emplace_back(std::move(component));
        }
      }

      token = tokenizer.next();
    }
  }

private:
  details::Tokenizer tokenizer_;
  RuleParser::SecurityStats* securityStats_ = nullptr;
};

std::vector<Rule> RebaseAtRuleSourceOffsets(std::vector<Rule> rules, std::size_t prefixBytes) {
  for (Rule& rule : rules) {
    if (auto* atRule = std::get_if<AtRule>(&rule.value)) {
      atRule->sourceOffset = atRule->sourceOffset.addParentOffset(FileOffset::Offset(prefixBytes));
    }
  }
  return rules;
}

}  // namespace

std::vector<Rule> RuleParser::ParseStylesheet(std::string_view str, SecurityStats* securityStats) {
  const std::string_view body = RuleParserImpl::maybeRemoveCharset(str);
  RuleParserImpl parser(body, securityStats);
  return RebaseAtRuleSourceOffsets(parser.parseStylesheet(), str.size() - body.size());
}

std::vector<Rule> RuleParser::ParseListOfRules(std::string_view str, SecurityStats* securityStats) {
  const std::string_view body = RuleParserImpl::maybeRemoveCharset(str);
  RuleParserImpl parser(body, securityStats);
  return RebaseAtRuleSourceOffsets(parser.parseListOfRules(ListOfRulesFlags::None),
                                   str.size() - body.size());
}

std::optional<Rule> RuleParser::ParseRule(std::string_view str) {
  RuleParserImpl parser(str);
  return parser.parseRule();
}

}  // namespace donner::css::parser
