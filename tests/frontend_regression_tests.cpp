#include "project/parser/source_token_binding_policy.hpp"
#include <cstdlib>
#ifdef CW_PUBLISH_NO_SHA256_AB
#include "project/file/publish_hash_policy.hpp"
#endif
#include "project/frontend/directive_executor.hpp"
#include "project/frontend/lexer.hpp"
#include "project/frontend/lexical_symbols_v2.hpp"
#include "project/frontend/prepared_frontend_v2.hpp"
#include "project/frontend/prepared_include_v2.hpp"
#include "project/frontend/preprocessor_v2.hpp"
#include "project/frontend/lexical_generation.hpp"
#include "project/frontend/source_discovery.hpp"
#include "project/frontend/semantic_input.hpp"
#include "project/graph/graph.hpp"
#include "project/graph/graph_delta.hpp"
#include "project/parser/header_semantic_space.hpp"
#include "project/parser/parser.hpp"
#include "project/parser/header_parser_v2.hpp"
#ifdef CW_HEADER_STATE_LAZY_AB
#include <cstdlib>
#endif
#include "project/parser/source_endpoint_resolver.hpp"
#include "project/preprocessor/preprocessor.hpp"
#include "project/preprocessor_configuration.hpp"
#include "project/semantic/identity.hpp"
#include "project/source/source_map.hpp"
#include "project/string/string_table.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <array>
#include <bit>
#include <iostream>
#include <vector>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

namespace cw::server {
namespace {

class test_state final {
public:
    [[nodiscard]] bool expect(
        bool condition,
        std::string_view name) {

        if (condition) {
            return true;
        }

        ++failures;
        std::cerr << "FAIL: " << name << '\n';
        return false;
    }

    std::size_t failures = 0;
};

class temporary_source final {
public:
    temporary_source(
        std::string_view label,
        std::string_view content) {

        const auto nonce =
            std::chrono::steady_clock::now().
                time_since_epoch().count();

        path_value =
            std::filesystem::temp_directory_path() /
            ("server_engine_v4_" +
             std::string{label} +
             "_" +
             std::to_string(nonce) +
             ".hpp");

        std::ofstream stream{
            path_value,
            std::ios::binary |
                std::ios::trunc};

        if (!stream) {
            throw std::runtime_error{
                "Cannot create temporary frontend source"};
        }

        stream.write(
            content.data(),
            static_cast<std::streamsize>(
                content.size()));

        if (!stream) {
            throw std::runtime_error{
                "Cannot write temporary frontend source"};
        }
    }

    temporary_source(
        const temporary_source&) = delete;

    temporary_source& operator=(
        const temporary_source&) = delete;

    ~temporary_source() {
        std::error_code error;
        std::filesystem::remove(
            path_value,
            error);
    }

    [[nodiscard]] const std::filesystem::path&
    path() const noexcept {
        return path_value;
    }

private:
    std::filesystem::path path_value;
};

[[nodiscard]] bool prepare_root(
    test_state& tests,
    const std::filesystem::path& path,
    file_context& files,
    lexical_generation& lexical,
    file_id& root,
    file_kind kind = file_kind::header) {

    root = {};

    if (!tests.expect(
            succeeded(
                files.resolve(
                    path,
                    kind,
                    root)) &&
                root,
            "resolve frontend root")) {

        return false;
    }

    file_acquire_job job;

    if (!tests.expect(
            succeeded(
                files.prepare_acquire(
                    root,
                    job)),
            "prepare frontend root acquisition")) {

        return false;
    }

    file_acquire_result result;
    file_context::execute_acquire(
        job,
        result);

    bool changed = false;

    if (!tests.expect(
            result.kind ==
                file_acquire_result_kind::present &&
            succeeded(
                files.apply_acquire(
                    result,
                    changed)) &&
            files.content_available(root),
            "materialize frontend root")) {

        return false;
    }

    if (!tests.expect(
            succeeded(
                lexical.reset(
                    files.size(),
                    1)),
            "reset lexical generation")) {

        return false;
    }

    lexical_stream stream;
    lexical_error error;

    if (!tests.expect(
            succeeded(
                lexer::tokenize(
                    root,
                    files.content(root),
                    stream,
                    &error)),
            "tokenize frontend root")) {

        return false;
    }

    return tests.expect(
        succeeded(
            lexical.publish(
                root,
                0,
                stream)),
        "publish frontend root lexical state");
}

[[nodiscard]] bool prepare_all_roots(
    test_state& tests,
    file_context& files,
    lexical_generation& lexical,
    std::span<const file_id> roots) {

    if (!tests.expect(
            succeeded(
                lexical.reset(
                    files.size(),
                    1)),
            "reset multi-root lexical generation")) {

        return false;
    }

    for (const auto root : roots) {
        file_acquire_job job;

        if (!tests.expect(
                succeeded(
                    files.prepare_acquire(
                        root,
                        job)),
                "prepare multi-root acquisition")) {

            return false;
        }

        file_acquire_result result;
        file_context::execute_acquire(
            job,
            result);

        bool changed = false;

        if (!tests.expect(
                result.kind ==
                    file_acquire_result_kind::present &&
                succeeded(
                    files.apply_acquire(
                        result,
                        changed)) &&
                files.content_available(root),
                "materialize multi-root input")) {

            return false;
        }

        lexical_stream stream;
        lexical_error error;

        if (!tests.expect(
                succeeded(
                    lexer::tokenize(
                        root,
                        files.content(root),
                        stream,
                        &error)) &&
                succeeded(
                    lexical.publish(
                        root,
                        0,
                        stream)),
                "publish multi-root lexical state")) {

            return false;
        }
    }

    return true;
}

[[nodiscard]] server_status parse_file(
    test_state& tests,
    const std::filesystem::path& path,
    parser_failure& failure) {

    file_context files;
    lexical_generation lexical;
    file_id root;

    if (!prepare_root(
            tests,
            path,
            files,
            lexical,
            root)) {

        return server_status::
            project_configuration_invalid;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;

    return parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
}



// PARSER-V2-CURSOR-DECODE-09: ordinary, extended and malformed word streams.
#ifdef CW_HEADER_TOKEN_ONLY_V2
void test_header_token_only_32(test_state& tests) {
    const file_id file{1};
    const auto text = std::string{"#define PICK 1\n#if PICK\n#include \"a.h\"\n#endif\n"} +
        "struct Long { int values[42]; }; /*" + std::string(70000, 'x') +
        "*/ struct More { char name[4]; };\n";
    lexical_stream compact, only;
    std::vector<header_lexical_token> ready;
    only.capture_header_tokens(&ready, true);
    if (!tests.expect(succeeded(lexer::tokenize(file, text, compact)) &&
            succeeded(lexer::tokenize(file, text, only)), "lex Header into each representation")) return;
    tests.expect(only.words().empty() && only.word_count() == 0 &&
            only.token_count() == ready.size() && only.directive_count() == 4,
        "token-only Header never emits compact words and retains sparse directive anchors");
    lexical_generation compact_generation;
    tests.expect(succeeded(compact_generation.reset(1, 1)) &&
            !succeeded(compact_generation.publish(file, 0, only)) && !compact_generation.contains(file),
        "token-only Header cannot be mistaken for persisted compact lexical state");
    std::uint32_t word = 0, source = 0;
    for (const auto& token : ready) {
        frontend_token reference;
        if (!tests.expect(succeeded(decode_frontend_token(compact.words(), file, word, source, reference)),
                "decode Header compact reference")) return;
        tests.expect(token.kind == reference.kind && token.source_offset == reference.source_offset &&
                token.source_length == reference.source_length,
            "token-only Header is identical to compact reference including extended offsets");
    }
    tests.expect(word == compact.word_count(), "token-only Header covers complete lexical stream");
    for (const auto& anchor : only.directives()) {
        tests.expect(anchor.word_offset < ready.size() &&
            (ready[anchor.word_offset].kind == token_kind::pp_define ||
             ready[anchor.word_offset].kind == token_kind::pp_if ||
             ready[anchor.word_offset].kind == token_kind::pp_include ||
             ready[anchor.word_offset].kind == token_kind::pp_endif),
            "token-only directive anchor addresses a directive token");
    }
}
#endif

void test_semantic_cursor_v2_decode_09(test_state& tests) {
    const file_id file{1};
    std::string text(70500, ' ');
    text.replace(0, 5, "Alpha");
    text.replace(70000, 4, "Beta");

    string_table strings;
    string_id alpha;
    string_id beta;
    lexical_symbol_stream_v2 symbols;
    lexical_symbol_resolution_v2 resolution;
    prepared_literal_stream_v2 numbers;
    prepared_number_v2 constant{};
    constant.kind = prepared_number_kind_v2::unsigned_integer;
    constant.bits = 42;

    if (!tests.expect(
            succeeded(strings.intern("Alpha", alpha)) &&
            succeeded(strings.intern("Beta", beta)) &&
            succeeded(symbols.reset(file, text.size())) &&
            succeeded(symbols.record_identifier(text, 1u, 0u, 5u)) &&
            succeeded(symbols.record_identifier(text, 2u, 70000u, 4u)) &&
            succeeded(resolution.reset(file, 2)) &&
            succeeded(resolution.set(local_symbol_id_v2{1}, alpha)) &&
            succeeded(resolution.set(local_symbol_id_v2{2}, beta)) &&
            succeeded(numbers.reset(file)) &&
            succeeded(numbers.record(constant)),
            "CURSOR-DECODE-09 prepare canonical symbol and numeric inputs")) {
        return;
    }

    const std::array<std::uint32_t, 7> mixed{
        lexical_token::make(token_kind::identifier, 0, 5).value(),
        lexical_token::make(token_kind::semicolon, 5, 1).value(),
        lexical_token::make(token_kind::identifier,
            lexical_token::extended_delta, 4).value(), 69995,
        lexical_token::make(token_kind::pp_number, 0,
            lexical_token::extended_length).value(), 400,
        lexical_token::make(token_kind::semicolon, 0, 1).value(),
    };
    const prepared_lexical_input_v2 input{
        file, mixed, &symbols, &resolution, &numbers};
    semantic_cursor_v2 cursor;
    if (!tests.expect(succeeded(cursor.start(input)),
            "CURSOR-DECODE-09 start mixed stream")) return;

    const auto* current = cursor.current();
    tests.expect(current && current->kind == token_kind::identifier &&
        current->source_offset == 0 && current->source_length == 5 &&
        current->identifier == alpha && !current->number.valid(),
        "CURSOR-DECODE-09 first ordinary token");

    if (!tests.expect(succeeded(cursor.advance()),
            "CURSOR-DECODE-09 advance ordinary token")) return;
    current = cursor.current();
    tests.expect(current && current->kind == token_kind::semicolon &&
        current->source_offset == 5 && current->source_length == 1 &&
        !current->identifier && !current->number.valid(),
        "CURSOR-DECODE-09 inline delta and length");

    if (!tests.expect(succeeded(cursor.advance()),
            "CURSOR-DECODE-09 advance extended delta")) return;
    current = cursor.current();
    tests.expect(current && current->kind == token_kind::identifier &&
        current->source_offset == 70000 && current->source_length == 4 &&
        current->identifier == beta && !current->number.valid(),
        "CURSOR-DECODE-09 extended delta and canonical second identifier");

    if (!tests.expect(succeeded(cursor.advance()),
            "CURSOR-DECODE-09 advance extended length")) return;
    current = cursor.current();
    tests.expect(current && current->kind == token_kind::pp_number &&
        current->source_offset == 70000 && current->source_length == 400 &&
        !current->identifier && current->number.valid() &&
        current->number.bits == 42,
        "CURSOR-DECODE-09 extended length and number occurrence");

    if (!tests.expect(succeeded(cursor.advance()),
            "CURSOR-DECODE-09 advance final ordinary token")) return;
    current = cursor.current();
    tests.expect(current && current->kind == token_kind::semicolon &&
        current->source_offset == 70000 && current->source_length == 1 &&
        !current->identifier && !current->number.valid(),
        "CURSOR-DECODE-09 no stale identifier or number");
    tests.expect(succeeded(cursor.advance()) && cursor.finished() &&
        cursor.current() == nullptr && !cursor.at(token_kind::semicolon) &&
        !succeeded(cursor.advance()),
        "CURSOR-DECODE-09 EOF and rejection after EOF");

#ifdef CW_HEADER_LEXER_TOKENS_V2
    const std::array<header_lexical_token, 5> ready{{
        {0, 5, token_kind::identifier}, {5, 1, token_kind::semicolon},
        {70000, 4, token_kind::identifier}, {70000, 400, token_kind::pp_number},
        {70000, 1, token_kind::semicolon}}};
    semantic_cursor_v2 direct, reference;
    const prepared_lexical_input_v2 direct_input{
        file, {}, &symbols, &resolution, &numbers, ready};
    if (!tests.expect(succeeded(direct.start(direct_input)) && succeeded(reference.start(input)),
            "Header ready cursor starts without compact words")) return;
    for (std::size_t i = 0; i < ready.size(); ++i) {
        const auto* a = direct.current();
        const auto* b = reference.current();
        if (!tests.expect(a && b, "ready and compact cursors expose the same token count")) return;
        tests.expect(a->file == b->file && a->kind == b->kind &&
            a->source_offset == b->source_offset && a->source_length == b->source_length &&
            a->identifier == b->identifier && a->number.kind == b->number.kind &&
            a->number.bits == b->number.bits && direct.offset() == reference.offset(),
            "Header ready replay preserves canonical identifiers, numbers and source ranges");
        if (!tests.expect(succeeded(direct.advance()) && succeeded(reference.advance()),
                "ready and compact cursors advance identically")) return;
    }
    tests.expect(direct.finished() && !direct.current() && !succeeded(direct.advance()),
        "Header ready replay preserves EOF semantics");
    auto malformed_ready = ready;
    malformed_ready[0].source_length = static_cast<std::uint32_t>(text.size() + 1);
    const prepared_lexical_input_v2 invalid_ready{
        file, {}, &symbols, &resolution, &numbers, malformed_ready};
    tests.expect(!succeeded(direct.start(invalid_ready)) && !direct.current(),
        "Header ready replay rejects invalid byte ranges");

#endif

    // Separate stream: both escape words, including on the very first token.
    lexical_symbol_stream_v2 empty_symbols;
    lexical_symbol_resolution_v2 empty_resolution;
    prepared_literal_stream_v2 empty_numbers;
    if (!tests.expect(succeeded(empty_symbols.reset(file, text.size())) &&
            succeeded(empty_resolution.reset(file, 0)) &&
            succeeded(empty_numbers.reset(file)),
            "CURSOR-DECODE-09 prepare empty auxiliary tables")) return;

    const std::array<std::uint32_t, 3> extended{
        lexical_token::make(token_kind::string_literal,
            lexical_token::extended_delta,
            lexical_token::extended_length).value(), 70000, 400,
    };
    semantic_cursor_v2 wide;
    const prepared_lexical_input_v2 wide_input{
        file, extended, &empty_symbols, &empty_resolution, &empty_numbers};
    tests.expect(succeeded(wide.start(wide_input)) && wide.current() &&
        wide.current()->source_offset == 70000 &&
        wide.current()->source_length == 400 &&
        succeeded(wide.advance()) && wide.finished(),
        "CURSOR-DECODE-09 simultaneous extended delta and length");

    const std::array<std::uint32_t, 1> truncated{
        lexical_token::make(token_kind::semicolon,
            lexical_token::extended_delta, 1).value(),
    };
    semantic_cursor_v2 invalid;
    const prepared_lexical_input_v2 truncated_input{
        file, truncated, &empty_symbols, &empty_resolution, &empty_numbers};
    tests.expect(!succeeded(invalid.start(truncated_input)) &&
        invalid.current() == nullptr,
        "CURSOR-DECODE-09 truncated escape rejected");

    const std::array<std::uint32_t, 2> too_far{
        lexical_token::make(token_kind::semicolon, 0, 1).value(),
        lexical_token::make(token_kind::semicolon,
            lexical_token::extended_delta, 1).value(),
    };
    semantic_cursor_v2 invalid_tail;
    const prepared_lexical_input_v2 malformed_input{
        file, too_far, &empty_symbols, &empty_resolution, &empty_numbers};
    tests.expect(succeeded(invalid_tail.start(malformed_input)) &&
        !succeeded(invalid_tail.advance()) && invalid_tail.current() == nullptr &&
        !invalid_tail.at(token_kind::semicolon),
        "CURSOR-DECODE-09 truncated nonfirst escape rejected");

    const std::array<std::uint32_t, 2> out_of_bounds{
        lexical_token::make(token_kind::semicolon, 0, 1).value(),
        lexical_token::make(token_kind::semicolon, 65534, 1).value(),
    };
    // source_size 1 => the second inline token must fail source-range validation.
    lexical_symbol_stream_v2 short_symbols;
    lexical_symbol_resolution_v2 short_resolution;
    prepared_literal_stream_v2 short_numbers;
    if (!tests.expect(succeeded(short_symbols.reset(file, 1)) &&
            succeeded(short_resolution.reset(file, 0)) &&
            succeeded(short_numbers.reset(file)),
            "CURSOR-DECODE-09 short stream setup")) return;
    const prepared_lexical_input_v2 short_input{
        file, out_of_bounds, &short_symbols, &short_resolution, &short_numbers};
    semantic_cursor_v2 invalid_inline;
    tests.expect(succeeded(invalid_inline.start(short_input)) &&
        !succeeded(invalid_inline.advance()) &&
        invalid_inline.current() == nullptr,
        "CURSOR-DECODE-09 out-of-bounds inline delta rejected");
}

void test_semantic_cursor_v2_identifier_contract(test_state& tests) {
    const file_id file{1};string_table strings;string_id a,b;
    lexical_symbol_stream_v2 symbols;lexical_symbol_resolution_v2 resolution;
    prepared_literal_stream_v2 numbers;
    if(!tests.expect(succeeded(strings.intern("A",a))&&succeeded(strings.intern("B",b))&&
        succeeded(symbols.reset(file,3))&&succeeded(symbols.record_identifier("A B",1,0,1))&&
        succeeded(symbols.record_identifier("A B",2,2,1))&&succeeded(numbers.reset(file)),"cursor mapping fixture setup"))return;
    const std::array<std::uint32_t,2> words={
        lexical_token::make(token_kind::identifier,0,1).value(),
        lexical_token::make(token_kind::identifier,2,1).value()};
    semantic_cursor_v2 cursor;
    // Complete but undersized mapping: preserve failure at the second identifier.
    tests.expect(succeeded(resolution.reset(file,1))&&succeeded(resolution.set(local_symbol_id_v2{1},a)),"cursor mapping short mapping setup");
    prepared_lexical_input_v2 input{file,words,&symbols,&resolution,&numbers};
    tests.expect(succeeded(cursor.start(input))&&cursor.current()&&cursor.current()->identifier==a,"cursor mapping accepts valid first local ID");
    tests.expect(!succeeded(cursor.advance())&&cursor.current()==nullptr,"cursor mapping checks local ID against mapping size");
    // Reuse the cursor only after rebuilding an immutable mapping; start refreshes views.
    tests.expect(succeeded(resolution.reset(file,2))&&succeeded(resolution.set(local_symbol_id_v2{1},b))&&
        succeeded(resolution.set(local_symbol_id_v2{2},a)),"cursor mapping restart mapping setup");
    tests.expect(succeeded(cursor.start(input))&&cursor.current()&&cursor.current()->identifier==b&&
        succeeded(cursor.advance())&&cursor.current()&&cursor.current()->identifier==a&&succeeded(cursor.advance())&&cursor.finished(),
        "cursor mapping refreshes mapping and keeps occurrence order");
    // start must still validate file lineage and completeness, hiding old payloads.
    tests.expect(succeeded(resolution.reset(file_id{2},0)),"cursor mapping mismatched file setup");
    tests.expect(!succeeded(cursor.start(input))&&cursor.current()==nullptr,"cursor mapping rejects mismatched mapping file");
    tests.expect(succeeded(resolution.reset(file,2))&&succeeded(resolution.set(local_symbol_id_v2{1},a)),"cursor mapping incomplete mapping setup");
    tests.expect(!succeeded(cursor.start(input))&&cursor.current()==nullptr,"cursor mapping rejects incomplete resolutions");
    tests.expect(succeeded(resolution.set(local_symbol_id_v2{2},b)),"cursor mapping complete mapping setup");
    const std::array<std::uint32_t,3> extra={words[0],words[1],lexical_token::make(token_kind::identifier,0,1).value()};
    input.words=extra;
    tests.expect(succeeded(cursor.start(input))&&succeeded(cursor.advance())&&!succeeded(cursor.advance())&&cursor.current()==nullptr,
        "cursor mapping rejects missing identifier occurrence without stale payload");
}

void test_lexical_symbols_v2(
    test_state& tests) {

    constexpr std::string_view first_source =
        "Value Value fR69jFyF int Qfjmj25K;";

    constexpr std::string_view second_source =
        "Output Value Input Qfjmj25K fR69jFyF;";

    lexical_stream first_lexical;
    lexical_stream second_lexical;

    lexical_symbol_stream_v2 first_symbols;
    lexical_symbol_stream_v2 second_symbols;

    lexical_error first_error;
    lexical_error second_error;

    if (!tests.expect(
            succeeded(
                lexer::tokenize(
                    file_id{1},
                    first_source,
                    first_lexical,
                    &first_error,
                    &first_symbols)) &&
            succeeded(
                lexer::tokenize(
                    file_id{2},
                    second_source,
                    second_lexical,
                    &second_error,
                    &second_symbols)),
            "Lexer V2 records file-local symbols without global state")) {

        return;
    }

    const auto collision_left =
        first_symbols.identifier_symbol(2);

    const auto collision_right =
        first_symbols.identifier_symbol(3);

    const auto* collision_left_record =
        first_symbols.symbol(
            collision_left);

    const auto* collision_right_record =
        first_symbols.symbol(
            collision_right);

    tests.expect(
        first_symbols.identifier_count() == 4 &&
        first_symbols.symbol_count() == 3 &&
        first_symbols.identifier_symbol(0) ==
            first_symbols.identifier_symbol(1),
        "Lexer V2 deduplicates repeated identifiers inside one file");

    tests.expect(
        collision_left &&
        collision_right &&
        collision_left != collision_right &&
        collision_left_record != nullptr &&
        collision_right_record != nullptr &&
        collision_left_record->hash ==
            collision_right_record->hash,
        "Lexer V2 keeps exact spellings distinct across an FNV32 collision");

    const std::array<lexical_symbol_source_v2, 2>
        forward{
            lexical_symbol_source_v2{
                &first_symbols,
                first_source},
            lexical_symbol_source_v2{
                &second_symbols,
                second_source},
        };

    string_table forward_strings;

    std::vector<lexical_symbol_resolution_v2>
        forward_resolution;

    if (!tests.expect(
            succeeded(
                merge_lexical_symbols_v2(
                    forward,
                    forward_strings,
                    forward_resolution)) &&
            forward_resolution.size() == 2 &&
            forward_strings.size() == 5,
            "Lexer V2 deterministically merges unique local spellings")) {

        return;
    }

    const auto value =
        forward_strings.find("Value");

    const auto first_collision =
        forward_strings.find("fR69jFyF");

    const auto second_collision =
        forward_strings.find("Qfjmj25K");

    tests.expect(
        value &&
        first_collision &&
        second_collision &&
        first_collision !=
            second_collision &&
        forward_resolution[0].
            resolve_identifier(
                first_symbols,
                0) == value &&
        forward_resolution[0].
            resolve_identifier(
                first_symbols,
                1) == value &&
        forward_resolution[0].
            resolve_identifier(
                first_symbols,
                2) == first_collision &&
        forward_resolution[0].
            resolve_identifier(
                first_symbols,
                3) == second_collision,
        "Lexer V2 resolves identifier occurrences directly through local symbols");

    const std::array<lexical_symbol_source_v2, 2>
        reverse{
            lexical_symbol_source_v2{
                &second_symbols,
                second_source},
            lexical_symbol_source_v2{
                &first_symbols,
                first_source},
        };

    string_table reverse_strings;

    std::vector<lexical_symbol_resolution_v2>
        reverse_resolution;

    if (!tests.expect(
            succeeded(
                merge_lexical_symbols_v2(
                    reverse,
                    reverse_strings,
                    reverse_resolution)) &&
            reverse_resolution.size() == 2 &&
            reverse_strings.size() ==
                forward_strings.size(),
            "Lexer V2 merge accepts reversed file completion order")) {

        return;
    }

    for (const auto spelling : {
             std::string_view{"Value"},
             std::string_view{"Input"},
             std::string_view{"Output"},
             std::string_view{"fR69jFyF"},
             std::string_view{"Qfjmj25K"}}) {

        const auto forward_id =
            forward_strings.find(
                spelling);

        const auto reverse_id =
            reverse_strings.find(
                spelling);

        tests.expect(
            forward_id &&
            reverse_id &&
            forward_id.value() ==
                reverse_id.value(),
            "Lexer V2 global string_id is independent of file completion order");
    }
}


// LEX-SYMBOL-GROWTH-04: exercise the old pathological reserve(size+1)
// path with thousands of unique names followed by repeated occurrences.
void test_lexical_symbols_v2_growth_04(test_state& tests) {
    constexpr std::size_t unique_count = 4096;
    constexpr std::size_t repeat_count = 4096;

    std::string source;
    source.reserve((unique_count + repeat_count) * 12);

    for (std::size_t occurrence = 0;
         occurrence < unique_count + repeat_count;
         ++occurrence) {
        source += "Field" + std::to_string(occurrence % unique_count);
        source.push_back(' ');
    }

    lexical_stream words;
    lexical_symbol_stream_v2 symbols;
    lexical_error error;
    if (!tests.expect(
            succeeded(lexer::tokenize(
                file_id{13}, source, words, &error, &symbols)) &&
            symbols.symbol_count() == unique_count &&
            symbols.identifier_count() == unique_count + repeat_count,
            "LEX-SYMBOL-GROWTH-04 many unique and repeated identifiers")) {
        return;
    }

    bool stable = true;
    for (std::size_t occurrence = 0;
         occurrence < unique_count + repeat_count;
         ++occurrence) {
        const auto slot =
            symbols.identifier_symbol(occurrence);
        if (slot.value() != 1 + occurrence % unique_count ||
            symbols.spelling(slot, source) !=
                "Field" + std::to_string(occurrence % unique_count)) {
            stable = false;
            break;
        }
    }
    tests.expect(stable,
        "LEX-SYMBOL-GROWTH-04 stable one-based IDs and spelling order");

    constexpr std::string_view reused = "Again Again";
    if (!tests.expect(
            succeeded(lexer::tokenize(
                file_id{14}, reused, words, &error, &symbols)) &&
            symbols.symbol_count() == 1 &&
            symbols.identifier_count() == 2,
            "LEX-SYMBOL-GROWTH-04 reset reuses geometric capacity")) {
        return;
    }

    const auto first = symbols.identifier_symbol(0);
    tests.expect(
        first && first == symbols.identifier_symbol(1) &&
        symbols.spelling(first, reused) == "Again",
        "LEX-SYMBOL-GROWTH-04 reset clears hash slots and old IDs");
}

void test_prepared_include_v2(
    test_state& tests) {

    const temporary_source included{
        "prepared_include_leaf",
        "struct Included { int Value; };\n"};

    const auto include_name =
        included.path().
            filename().
            string();

    const std::string root_text =
        "#include \"" +
        include_name +
        "\"\n"
        "struct Root { Included* Value; };\n";

    const temporary_source root_source{
        "prepared_include_root",
        root_text};

    file_context files;
    file_id root;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    root_source.path(),
                    file_kind::header,
                    root)) &&
            root,
            "resolve prepared-include V2 root")) {

        return;
    }

    preprocessor_configuration configuration;
    configuration.root_directory =
        root_source.path().
            parent_path();

    prepared_include_closure_v2 closure;
    prepared_include_failure_v2 failure;
    // PARSER-V2-PERF-03: validate opt-in metrics on a two-file include graph.
    prepared_include_profile_v2 profile;

    const std::array<file_id, 1>
        roots{root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    files,
                    roots,
                    configuration,
                    closure,
                    &failure,
                    &profile)),
            "prepare existing direct include closure before semantic replay")) {

        return;
    }

    tests.expect(
        profile.frontiers >= 2 && profile.peak_frontier_files >= 1 &&
        profile.ready_files == closure.file_count() &&
        profile.lexed_files == closure.file_count() &&
        profile.include_records >= 1 &&
        profile.total_ms >= profile.lexical_wall_ms &&
        profile.materialize_wall_ms >= profile.acquisition_read_wall_ms,
        "PERF-03 opt-in physical profile records include closure stages");

    const auto view =
        closure.view();

    const auto* root_file =
        view.file(
            root);

    const auto* include =
        root_file != nullptr &&
            root_file->includes.size() == 1
        ? &root_file->includes[0]
        : nullptr;

    const auto* included_file =
        include != nullptr &&
            include->target
        ? view.file(
            include->target)
        : nullptr;

    tests.expect(
        closure.file_count() == 2 &&
        root_file != nullptr &&
        root_file->symbols != nullptr &&
        include != nullptr &&
        include->state ==
            prepared_include_state_v2::ready &&
        included_file != nullptr &&
        included_file->symbols != nullptr &&
        (!included_file->words.empty() || !included_file->ready_tokens.empty()),
        "prepared include closure owns lexical/local-symbol state for target");

    tests.expect(
        files.dependencies(
            root).empty() &&
        (include == nullptr ||
         !include->target ||
         files.dependencies(
             include->target).empty()),
        "speculative include preparation publishes no semantic dependency edges");

    const auto nonce =
        std::chrono::steady_clock::now().
            time_since_epoch().
            count();

    const auto missing_name =
        "__server_engine_v4_missing_prepared_v2_" +
        std::to_string(
            nonce) +
        ".hpp";

    const std::string missing_text =
        "#ifdef NEVER\n"
        "#include \"" +
        missing_name +
        "\"\n"
        "#endif\n"
        "struct Keep { int X; };\n";

    const temporary_source missing_root_source{
        "prepared_include_missing",
        missing_text};

    file_context missing_files;
    file_id missing_root;

    if (!tests.expect(
            succeeded(
                missing_files.resolve(
                    missing_root_source.path(),
                    file_kind::header,
                    missing_root)) &&
            missing_root,
            "resolve missing prepared-include V2 root")) {

        return;
    }

    preprocessor_configuration
        missing_configuration;

    missing_configuration.root_directory =
        missing_root_source.path().
            parent_path();

    prepared_include_closure_v2
        missing_closure;

    const std::array<file_id, 1>
        missing_roots{
            missing_root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    missing_files,
                    missing_roots,
                    missing_configuration,
                    missing_closure,
                    &failure)),
            "speculative missing include does not fail physical preparation")) {

        return;
    }

    const auto missing_view =
        missing_closure.view();

    const auto* missing_file =
        missing_view.file(
            missing_root);

    const auto* missing_include =
        missing_file != nullptr &&
            missing_file->includes.size() == 1
        ? &missing_file->includes[0]
        : nullptr;

    tests.expect(
        missing_closure.file_count() == 1 &&
        missing_include != nullptr &&
        missing_include->state ==
            prepared_include_state_v2::missing &&
        !missing_include->target &&
        missing_files.dependencies(
            missing_root).empty(),
        "inactive-capable missing include is recorded without semantic publication");
}


void test_owned_verified_content(test_state& tests) {
    for (const auto& expected : {std::string{}, std::string{"short\0text", 10},
             std::string(131089, 'x')}) {
        temporary_source source{"owned_verified_content", expected};
        file_context files;
        file_id root;
        if (!tests.expect(succeeded(files.enable_owned_content()) &&
                succeeded(files.resolve(source.path(), file_kind::source, root)),
                "enable owned snapshot storage")) return;
        file_acquire_job job;
        file_acquire_result result;
        if (!tests.expect(succeeded(files.prepare_acquire(root, job)),
                "prepare verified owned acquisition")) return;
        file_context::execute_acquire(job, result);
        const auto original_data = result.snapshot.bytes.data();
        const auto digest = result.snapshot.content_hash;
        const auto token = result.snapshot.change_token;
        const auto token_available = result.snapshot.change_token_available;
        bool changed = false;
        if (!tests.expect(result.kind == file_acquire_result_kind::present &&
                digest == hash_file_content(expected) &&
                succeeded(files.adopt_acquire(result, changed)) && changed &&
                files.content_available(root) && files.content(root) == expected,
                "adopt verified empty, short and large snapshots")) return;
        const auto retained = files.content(root);
        const auto* physical = files.physical(root);
        tests.expect(physical != nullptr && physical->content_hash == digest &&
            physical->has_change_token() == token_available &&
            (!token_available || (physical->change_token.volume_serial == token.volume_serial &&
                physical->change_token.file_reference == token.file_reference &&
                physical->change_token.file_usn == token.file_usn)),
            "owned publication preserves hash and change proof");
        if (expected.size() > 1024)
            tests.expect(retained.data() == original_data, "large snapshot buffer is transferred without copying");

        // Force both file-table and owned-buffer-table growth. This also tests
        // stable short-string storage while includes append new file identities.
        for (std::size_t i = 0; i < 257; ++i) {
            auto path = source.path();
            path += ".included-" + std::to_string(i);
            file_acquire_result additional;
            additional.kind = file_acquire_result_kind::present;
            additional.snapshot.bytes = "small";
            additional.snapshot.content_hash = hash_file_content("small");
            if (!tests.expect(succeeded(files.resolve(path, file_kind::header, additional.file)) &&
                    succeeded(files.adopt_acquire(additional, changed)),
                    "append owned include snapshot")) return;
        }
        tests.expect(files.content(root).data() == retained.data() && retained == expected,
            "owned snapshot views survive file table growth");

        file_acquire_result repeated;
        repeated.file = root;
        repeated.kind = file_acquire_result_kind::present;
        repeated.snapshot.bytes = expected;
        repeated.snapshot.content_hash = digest;
        changed = true;
        tests.expect(succeeded(files.adopt_acquire(repeated, changed)) && !changed &&
            repeated.snapshot.bytes == expected, "identical repeated acquisition is non-consuming");
        repeated.snapshot.bytes = expected + "changed";
        repeated.snapshot.content_hash = hash_file_content(repeated.snapshot.bytes);
        tests.expect(files.adopt_acquire(repeated, changed) == server_status::unsupported &&
            files.content(root) == expected, "owned snapshots reject changed content after publication");
        repeated.kind = file_acquire_result_kind::missing;
        tests.expect(files.adopt_acquire(repeated, changed) == server_status::unsupported &&
            files.content(root) == expected, "owned snapshots reject removal after publication");
        repeated.kind = file_acquire_result_kind::changed_during_read;
        tests.expect(files.adopt_acquire(repeated, changed) == server_status::io_error &&
            files.content(root) == expected, "owned snapshots preserve acquisition error handling");
    }

    // Non-consuming publication remains available for configuration readers,
    // which inspect result.snapshot.bytes after publishing the physical state.
    temporary_source source{"owned_configuration", "{}"};
    file_context files;
    file_acquire_job job;
    file_acquire_result result;
    bool changed = false;
    if (!tests.expect(succeeded(files.enable_owned_content()) &&
            succeeded(files.resolve(source.path(), file_kind::project, result.file)) &&
            succeeded(files.prepare_acquire(result.file, job)), "prepare owned configuration")) return;
    file_context::execute_acquire(job, result);
    tests.expect(succeeded(files.apply_acquire(result, changed)) &&
        result.snapshot.bytes == "{}" && files.content(result.file) == "{}",
        "configuration snapshot remains readable after ordinary publication");
}

void test_stable_snapshot_proofs(test_state& tests) {
    const std::string bytes = "stable snapshot\n" + std::string(65537, 'z');
    temporary_source source{"stable_snapshot_proofs", bytes};
    file_content_snapshot snapshot;
    file_content_proof proof;
    if (!tests.expect(acquire_file_content(source.path(), snapshot) == file_content_result::acquired &&
            acquire_file_content_proof(source.path(), proof) == file_content_result::acquired,
            "acquire stable snapshot and streaming proof")) return;
    tests.expect(snapshot.bytes == bytes && snapshot.content_hash == hash_file_content(bytes) &&
        snapshot.content_hash == proof.content_hash && snapshot.observation == proof.observation &&
        snapshot.observation.size == bytes.size() && snapshot.observation.write_time_ticks ==
            std::filesystem::last_write_time(source.path()).time_since_epoch().count(),
        "snapshot and streaming proof preserve exact content and observation");
    file_content_snapshot content_only;
    tests.expect(acquire_file_content(source.path(), content_only, false) == file_content_result::acquired &&
        content_only.bytes == snapshot.bytes && content_only.content_hash == snapshot.content_hash &&
        content_only.observation == snapshot.observation && !content_only.change_token_available &&
        !content_only.change_token, "content-only acquisition preserves verified snapshot without a token");
    file_context publish_files;
    file_id root;
    file_acquire_job publish_job;
    file_acquire_result publish_result;
    if (!tests.expect(succeeded(publish_files.configure_publish_acquisition()) &&
            succeeded(publish_files.resolve(source.path(), file_kind::source, root)) &&
            succeeded(publish_files.prepare_acquire(root, publish_job)) &&
            !publish_job.capture_change_token, "PUBLISH propagates content-only policy to acquisition jobs")) return;
    file_context::execute_acquire(publish_job, publish_result);
    bool changed = false;
    tests.expect(publish_result.kind == file_acquire_result_kind::present &&
        !publish_result.snapshot.change_token_available &&
        publish_result.snapshot.content_hash == (publish_job.calculate_content_hash
            ? snapshot.content_hash : file_content_hash{}) &&
        succeeded(publish_files.adopt_acquire(publish_result, changed)) &&
        publish_files.content(root) == bytes && !publish_files.physical(root)->has_change_token(),
        "PUBLISH retains stable bytes under its digest policy without BUILD change tokens");
    file_content_snapshot unhashed;
    tests.expect(acquire_file_content(source.path(), unhashed, false, false) == file_content_result::acquired &&
        unhashed.bytes == bytes && unhashed.content_hash == file_content_hash{} &&
        !unhashed.change_token_available, "explicit fresh snapshot skips digest without changing bytes");
    // A no-digest context must compare actual bytes when asked to adopt again.
    if (!publish_job.calculate_content_hash) {
        file_acquire_result repeat;
        repeat.file = root;
        repeat.kind = file_acquire_result_kind::present;
        repeat.snapshot.bytes = bytes;
        tests.expect(succeeded(publish_files.adopt_acquire(repeat, changed)) && !changed,
            "unhashed repeated snapshot recognizes equal bytes");
        repeat.snapshot.bytes[0] ^= 1;
        tests.expect(publish_files.adopt_acquire(repeat, changed) == server_status::unsupported &&
            publish_files.content(root) == bytes,
            "unhashed repeated snapshot rejects changed bytes and preserves immutable content");
        construction_content_hash aggregate;
        tests.expect(publish_files.calculate_content_hash(std::span{&root, 1}, aggregate) == server_status::unsupported,
            "unhashed PUBLISH never exposes a zero digest as reusable aggregate proof");
    }
    file_change_token token;
    const auto captured = capture_file_change_token(source.path(), token);
    if (captured == file_token_result::available) {
        tests.expect(snapshot.change_token_available && proof.change_token_available &&
            snapshot.change_token.volume_serial == token.volume_serial &&
            snapshot.change_token.file_reference == token.file_reference &&
            snapshot.change_token.file_usn == token.file_usn &&
            proof.change_token.file_usn == token.file_usn,
            "same-handle and path-based change tokens agree");
        bool unchanged = false;
        tests.expect(prove_file_unchanged(source.path(), snapshot.change_token, unchanged) ==
            file_token_result::available && unchanged, "snapshot token proves unchanged content");
    }
    auto missing = source.path();
    missing += ".missing";
    tests.expect(acquire_file_content(missing, snapshot) == file_content_result::missing &&
        acquire_file_content_proof(missing, proof) == file_content_result::missing,
        "snapshot and streaming proof preserve missing-file classification");
}

void test_publish_physical_01(test_state& tests) {
    const temporary_source header{
        "publish_physical_01_header",
        "struct PublishPhysical01 { int Value; };\n"};
    const temporary_source source{
        "publish_physical_01_source",
        "PublishPhysical01 Instance;\n"};

    for (const bool owned : {false, true})
    for (const auto scope : {
        initial_lexical_scope::all_roots,
        initial_lexical_scope::source_only}) {

        file_context files;
        if (owned && !tests.expect(succeeded(files.enable_owned_content()),
                "PHYSICAL01 enable owned source snapshots")) return;
        file_id header_id;
        file_id source_id;
        if (!tests.expect(
                succeeded(files.resolve(header.path(), file_kind::header,
                                        header_id)) && header_id &&
                succeeded(files.resolve(source.path(), file_kind::source,
                                        source_id)) && source_id,
                "PHYSICAL01 resolve Header and Source")) return;

        lexical_generation lexical;
        source_preparation_failure failure;
        if (!tests.expect(
                succeeded(prepare_source_lexical_state(
                    files, lexical, &failure, scope)),
                "PHYSICAL01 initial physical preparation")) return;

        const bool all = scope == initial_lexical_scope::all_roots;
        if (!tests.expect(
                files.size() == 2 &&
                files.content_available(header_id) &&
                files.content_available(source_id) &&
                lexical.contains(header_id) == all &&
                lexical.contains(source_id),
                "PHYSICAL01 Header materialized, only selected lexed")) return;

        if (!all) {
            preprocessor_configuration configuration;
            prepared_include_closure_v2 closure;
            std::array<file_id, 1> roots{header_id};
            if (!tests.expect(
                    succeeded(prepare_header_include_closure_v2(
                        files, roots, configuration, closure)),
                    "PHYSICAL01 Header V2 independently prepares")) return;
            string_table strings;
            identity_space identities{strings};
            graph G;
            preprocessor_v2_failure preprocessing_failure;
            semantic_preprocessor_v2 input{
                files, closure.view(), configuration, strings,
                &preprocessing_failure};
            parser_v2_failure parse_failure;
            if (!tests.expect(
                    succeeded(input.start(header_id)),
                    "PHYSICAL01 Header V2 starts without old lexical")) return;
            header_parser_v2 parser{input, identities, G, &parse_failure};
            if (!tests.expect(
                    succeeded(parser.parse()) && input.finished() &&
                    G.type_count() > 0,
                    "PHYSICAL01 Header V2 publishes Graph")) return;
        }
    }

    // Header-only projects must still materialize Header bytes when the
    // selected legacy lexer has zero work and starts no worker lanes.
    file_context header_files;
    file_id header_id;
    if (!tests.expect(
            succeeded(header_files.resolve(header.path(), file_kind::header,
                                           header_id)) && header_id,
            "PHYSICAL01 resolve Header-only root")) return;
    lexical_generation header_lexical;
    if (!tests.expect(
            succeeded(prepare_source_lexical_state(
                header_files, header_lexical, nullptr,
                initial_lexical_scope::source_only)) &&
            header_files.content_available(header_id) &&
            !header_lexical.contains(header_id),
            "PHYSICAL01 Header-only zero legacy lexical lanes")) return;
}

// PARSER-V2-MACRO-FASTPATH-08: validate zero active definitions, including
// after undefine/reset when the hash table may retain allocated slots.
void test_macro_fastpath_08(test_state& tests) {
    string_table strings;
    string_id first;
    string_id second;

    if (!tests.expect(
            succeeded(strings.intern("Macro08First", first)) &&
            succeeded(strings.intern("Macro08Second", second)) &&
            first && second,
            "MACRO-FASTPATH-08 intern test spellings")) {
        return;
    }

    preprocessor macros{strings};
    preprocessor_expansion expansion;
    const auto same = [&](string_id input, string_id expected,
                          std::string_view label) {
        const auto status = macros.expand(input, expansion);
        static_cast<void>(tests.expect(succeeded(status) &&
                     expansion.kind == preprocessor_expansion_kind::identifier &&
                     expansion.identifier == expected, label));
    };
    const auto empty = [&](string_id input, std::string_view label) {
        const auto status = macros.expand(input, expansion);
        static_cast<void>(tests.expect(succeeded(status) &&
                     expansion.kind == preprocessor_expansion_kind::empty &&
                     !expansion.identifier, label));
    };

    same(first, first, "MACRO-FASTPATH-08 empty table preserves identifier");
    static_cast<void>(tests.expect(macros.size() == 0,
                 "MACRO-FASTPATH-08 initial active count is zero"));

    if (!tests.expect(succeeded(macros.define(first, second)),
                      "MACRO-FASTPATH-08 define replacement")) return;
    same(first, second, "MACRO-FASTPATH-08 replacement remains active");
    if (!tests.expect(succeeded(macros.define(second)),
                      "MACRO-FASTPATH-08 define empty replacement")) return;
    empty(first, "MACRO-FASTPATH-08 chained empty replacement");
    empty(second, "MACRO-FASTPATH-08 empty definition");

    if (!tests.expect(succeeded(macros.undefine(second)),
                      "MACRO-FASTPATH-08 undefine chained target")) return;
    same(first, second, "MACRO-FASTPATH-08 remaining definition preserved");

    if (!tests.expect(succeeded(macros.undefine(first)) && macros.size() == 0,
                      "MACRO-FASTPATH-08 remove last active definition")) return;
    same(first, first, "MACRO-FASTPATH-08 fast path after last undefine");
    same(second, second, "MACRO-FASTPATH-08 second identifier after undefine");

    if (!tests.expect(succeeded(macros.define(first)),
                      "MACRO-FASTPATH-08 redefine with empty replacement")) return;
    empty(first, "MACRO-FASTPATH-08 redefined empty replacement");
    macros.reset();
    static_cast<void>(tests.expect(macros.size() == 0,
                 "MACRO-FASTPATH-08 reset clears active definitions"));
    same(first, first, "MACRO-FASTPATH-08 fast path after reset");

    // string_id's numeric constructor is intentionally private. The
    // public default constructor supplies an invalid id (slot == 0).
    const auto bad = macros.expand(string_id{}, expansion);
    static_cast<void>(tests.expect(!succeeded(bad) && !expansion.identifier,
                 "MACRO-FASTPATH-08 invalid string_id remains rejected"));
}

// FRONTEND-PHYSICAL-11: directive anchor ordinal regression.
// Lexical data contains a >64KiB gap and a >255-byte identifier in an
// inactive branch; only direct #include directive ordinals are collected.
// HEADER-V2-SEMANTIC-14: exercise both the zero-definition bypass and the
// original active-macro path in one semantic preprocessor replay. This test
// uses production code; it does not depend on benchmark-only profiling.
void test_header_v2_semantic14_macro_transition(test_state& tests) {
    const auto scenario = [&](std::string_view name,
                              std::string_view source_text,
                              bool configured,
                              const std::vector<std::string>& expected) {
        const temporary_source source{name, source_text};
        file_context files;
        file_id root;
        if (!tests.expect(succeeded(files.resolve(
                source.path(), file_kind::header, root)) && root,
                "SEMANTIC-14 resolve fixture")) return;

        preprocessor_configuration cfg;
        cfg.root_directory = source.path().parent_path();
        if (configured) {
            cfg.predefines.push_back({"ALIAS", "ConfiguredName"});
        }
        const std::array<file_id, 1> roots{root};
        prepared_include_closure_v2 closure;
        prepared_include_failure_v2 physical_failure;
        if (!tests.expect(succeeded(prepare_header_include_closure_v2(
                files, roots, cfg, closure, &physical_failure)),
                "SEMANTIC-14 prepare fixture")) return;

        string_table strings;
        preprocessor_v2_failure error;
        semantic_preprocessor_v2 input{
            files, closure.view(), cfg, strings, &error};

        // A second start() proves reset clears the prior definition state.
        for (unsigned replay = 0; replay < 2; ++replay) {
            if (!tests.expect(succeeded(input.start(root)),
                    "SEMANTIC-14 start fixture")) return;
            std::vector<std::string> actual;
            std::size_t steps = 0;
            while (!input.finished() && steps++ < 256) {
                const auto* token = input.current();
                if (!tests.expect(token != nullptr,
                        "SEMANTIC-14 current token present")) return;
                if (token->kind == token_kind::identifier) {
                    if (!tests.expect(token->identifier &&
                            strings.contains(token->identifier),
                            "SEMANTIC-14 valid identifier")) return;
                    actual.emplace_back(strings.get(token->identifier));
                }
                if (!tests.expect(succeeded(input.advance()),
                        "SEMANTIC-14 advance fixture")) return;
            }
            if (!tests.expect(input.finished() && steps <= 256 &&
                    input.current() == nullptr &&
                    !input.at(token_kind::identifier),
                    "SEMANTIC-14 fixture completes")) return;
            if (!tests.expect(actual == expected,
                    "SEMANTIC-14 exact expansion and bypass ordering")) return;
        }
    };

    scenario("semantic14_local_transition",
        "Before\n"
        "#define ALIAS ActiveName\n"
        "ALIAS\n"
        "#ifdef ALIAS\n"
        "InBranch\n"
        "#endif\n"
        "#define ERASER\n"
        "ERASER\n"
        "#undef ALIAS\n"
        "ALIAS\n"
        "#undef ERASER\n"
        "After\n",
        false,
        {"Before", "ActiveName", "InBranch", "ALIAS", "After"});

    scenario("semantic14_config_transition",
        "Before\n"
        "ALIAS\n"
        "#ifdef ALIAS\n"
        "InBranch\n"
        "#endif\n"
        "#undef ALIAS\n"
        "ALIAS\n"
        "#define ALIAS AfterRedefine\n"
        "ALIAS\n"
        "#undef ALIAS\n"
        "After\n",
        true,
        {"Before", "ConfiguredName", "InBranch", "ALIAS",
         "AfterRedefine", "After"});
}

void test_prepared_include_anchor_replay_11(test_state& tests) {
    const temporary_source leaf_a{
        "physical_11_a", "#pragma once\nstruct Physical11A { int A; };\n"};
    const temporary_source leaf_b{
        "physical_11_b", "#pragma once\nstruct Physical11B { int B; };\n"};
    const std::string root_text =
        std::string{"#define ACTIVE\n"} +
        std::string(70000, ' ') + "#include \"" +
        leaf_a.path().filename().string() + "\"\n" +
        "#ifdef NOT_DEFINED\n"
        "#include \"physical_11_missing_never_92864.hpp\"\n"
        "#define LONG " + std::string(300, 'z') + "\n"
        "#endif\n"
        "#include \"" + leaf_b.path().filename().string() + "\"\n" +
        "#include \"" + leaf_a.path().filename().string() + "\"\n" +
        "struct Physical11Root { Physical11A* A; Physical11B* B; };\n";
    const temporary_source root_file{"physical_11_root", root_text};

    file_context files;
    file_id root;
    if (!tests.expect(succeeded(files.resolve(root_file.path(),
            file_kind::header, root)) && root,
            "PHYSICAL-11 resolve root")) return;

    preprocessor_configuration cfg;
    cfg.root_directory = root_file.path().parent_path();
    const std::array<file_id, 1> roots{root};
    prepared_include_closure_v2 closure;
    prepared_include_failure_v2 failure;
    if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            files, roots, cfg, closure, &failure)) && closure.file_count() == 3,
            "PHYSICAL-11 include closure with two unique leaves")) return;

    const auto* physical = closure.view().file(root);
    if (!tests.expect(physical && physical->includes.size() == 4,
            "PHYSICAL-11 four ordered direct include occurrences")) return;
    const auto& entries = physical->includes;
    const bool same_leaf = entries[0].target &&
        entries[0].target == entries[3].target;
    tests.expect(entries[0].state == prepared_include_state_v2::ready &&
        entries[1].state == prepared_include_state_v2::missing &&
        entries[2].state == prepared_include_state_v2::ready &&
        entries[3].state == prepared_include_state_v2::ready &&
        same_leaf && entries[0].target != entries[2].target,
        "PHYSICAL-11 exact include ordinal/state/target order");

    string_table strings;
    identity_space identities{strings};
    graph G;
    preprocessor_v2_failure preprocessing_error;
    semantic_preprocessor_v2 input{
        files, closure.view(), cfg, strings, &preprocessing_error};
    if (!tests.expect(succeeded(input.start(root)),
            "PHYSICAL-11 start active semantic input")) return;
    parser_v2_failure parser_error;
    header_parser_v2 parser{input, identities, G, &parser_error};
    tests.expect(succeeded(parser.parse()) && G.type_count() == 3,
        "PHYSICAL-11 inactive missing include ignored; pragma once and G parity");
}

// FRONTEND-PHYSICAL-12: same-directory positives shared across Header roots.
// Missing targets are deliberately probed again; no negative-cache shortcut.
void test_include_positive_resolution_reuse_12(test_state& tests) {
    const temporary_source leaf{"physical_12_shared",
        "#pragma once\nstruct Physical12Leaf { int value; };\n"};
    const auto spelling = leaf.path().filename().string();
    const std::string content_a =
        "#include \"" + spelling + "\"\n" +
        "#include \"physical_12_missing_never_73631.hpp\"\n" +
        "#include \"" + spelling + "\"\n";
    const std::string content_b =
        "#include \"" + spelling + "\"\n" +
        "#include \"physical_12_missing_never_73631.hpp\"\n";
    const temporary_source source_a{"physical_12_root_a", content_a};
    const temporary_source source_b{"physical_12_root_b", content_b};
    file_context files;
    file_id root_a;
    file_id root_b;
    if (!tests.expect(
            succeeded(files.resolve(source_a.path(), file_kind::header, root_a)) &&
            succeeded(files.resolve(source_b.path(), file_kind::header, root_b)) &&
            root_a && root_b && root_a != root_b,
            "PHYSICAL-12 resolve two roots")) return;
    preprocessor_configuration configuration;
    configuration.root_directory = source_a.path().parent_path();
    const std::array<file_id, 2> roots{root_a, root_b};
    prepared_include_closure_v2 closure;
    prepared_include_failure_v2 failure;
    prepared_include_profile_v2 profile;
    if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            files, roots, configuration, closure, &failure, &profile)) &&
            closure.file_count() == 3,
            "PHYSICAL-12 successful include closure")) return;
    const auto* first = closure.view().file(root_a);
    const auto* second = closure.view().file(root_b);
    if (!tests.expect(first && second && first->includes.size() == 3 &&
            second->includes.size() == 2,
            "PHYSICAL-12 include ordinals across roots")) return;
    const auto shared = first->includes[0].target;
    tests.expect(shared && first->includes[0].state == prepared_include_state_v2::ready &&
            first->includes[1].state == prepared_include_state_v2::missing &&
            first->includes[2].state == prepared_include_state_v2::ready &&
            second->includes[0].state == prepared_include_state_v2::ready &&
            second->includes[1].state == prepared_include_state_v2::missing &&
            shared == first->includes[2].target &&
            shared == second->includes[0].target,
            "PHYSICAL-12 repeated positive IDs; negative states preserved");
    tests.expect(profile.include_cache_lookups == 5 &&
            profile.include_positive_cache_hits == 2 &&
            profile.include_cache_misses == 3 &&
            profile.include_positive_cache_entries == 1 &&
            profile.include_file_resolve_calls == 1 &&
            profile.include_filesystem_probe_calls >= 3,
            "PHYSICAL-12 positive cache reuses paths, negatives re-probed");
}

// Quoted searches local first, angled searches configured include dirs first.
// The memo MUST NOT share an entry between these two search orders.
void test_include_form_search_order_12(test_state& tests) {
    const temporary_source local_leaf{"physical_12_form_leaf",
        "struct Physical12Local { int value; };\n"};
    const auto file_name = local_leaf.path().filename().string();
    const temporary_source root_file{"physical_12_form_root",
        "#include \"" + file_name + "\"\n#include <" + file_name + ">\n"};
    const auto directory = local_leaf.path().parent_path() /
        ("physical_12_alt_" + std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    struct directory_cleanup final {
        std::filesystem::path path;
        ~directory_cleanup() {
            std::error_code error;
            (void)std::filesystem::remove_all(path, error);
        }
    } cleanup{directory};
    std::error_code error;
    if (!tests.expect(std::filesystem::create_directory(directory, error) &&
            !error, "PHYSICAL-12 prepare alternate include directory")) return;
    {
        std::ofstream stream{directory / file_name,
            std::ios::binary | std::ios::trunc};
        stream << "struct Physical12Alternate { int value; };\n";
        if (!tests.expect(static_cast<bool>(stream),
                "PHYSICAL-12 create alternate include file")) return;
    }
    file_context files;
    file_id root;
    if (!tests.expect(succeeded(files.resolve(root_file.path(),
            file_kind::header, root)) && root,
            "PHYSICAL-12 resolve form root")) return;
    preprocessor_configuration cfg;
    cfg.root_directory = root_file.path().parent_path();
    cfg.include_directories.push_back(directory.filename().string());
    const std::array<file_id, 1> roots{root};
    prepared_include_closure_v2 closure;
    prepared_include_profile_v2 profile;
    prepared_include_failure_v2 failure;
    if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            files, roots, cfg, closure, &failure, &profile)) &&
            closure.file_count() == 3,
            "PHYSICAL-12 include form closure")) return;
    const auto* physical = closure.view().file(root);
    if (!tests.expect(physical && physical->includes.size() == 2,
            "PHYSICAL-12 two form-specific include ordinals")) return;
    tests.expect(physical->includes[0].target &&
        physical->includes[1].target &&
        physical->includes[0].state == prepared_include_state_v2::ready &&
        physical->includes[1].state == prepared_include_state_v2::ready &&
        physical->includes[0].target != physical->includes[1].target &&
        profile.include_positive_cache_hits == 0 &&
        profile.include_cache_misses == 2,
        "PHYSICAL-12 quoted/angled search precedence remains distinct");
}

void test_preprocessor_v2_include_execution(
    test_state& tests) {

    // Active include: #define/#ifdef executes, the already-prepared target is
    // canonicalized only when entered, dependency publication is semantic, and
    // Header Parser V2 sees the included declaration before the root resumes.
    const temporary_source included{
        "preprocessor_v2_active_leaf",
        "#pragma once\n"
        "struct Included { int Value; };\n"};

    const auto include_name =
        included.path().
            filename().
            string();

    const std::string active_text =
        "#define ENABLE_INCLUDE\n"
        "#ifdef ENABLE_INCLUDE\n"
        "#include \"" +
        include_name +
        "\"\n"
        "#endif\n"
        "struct Root { Included* Value; };\n";

    const temporary_source active_root_source{
        "preprocessor_v2_active_root",
        active_text};

    file_context active_files;
    file_id active_root;

    if (!tests.expect(
            succeeded(
                active_files.resolve(
                    active_root_source.path(),
                    file_kind::header,
                    active_root)) &&
            active_root,
            "resolve PREPROCESSOR-V2 active root")) {

        return;
    }

    preprocessor_configuration
        active_configuration;

    active_configuration.root_directory =
        active_root_source.path().
            parent_path();

    prepared_include_closure_v2
        active_closure;

    prepared_include_failure_v2
        preparation_failure;

    const std::array<file_id, 1>
        active_roots{
            active_root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    active_files,
                    active_roots,
                    active_configuration,
                    active_closure,
                    &preparation_failure)) &&
            active_closure.file_count() == 2,
            "prepare PREPROCESSOR-V2 active include closure")) {

        return;
    }

    const auto active_view =
        active_closure.view();

    const auto* active_root_file =
        active_view.file(
            active_root);

    const auto* active_include =
        active_root_file != nullptr &&
            active_root_file->includes.size() == 1
        ? &active_root_file->includes[0]
        : nullptr;

    if (!tests.expect(
            active_include != nullptr &&
            active_include->state ==
                prepared_include_state_v2::ready &&
            active_include->target,
            "PREPROCESSOR-V2 active include has prepared target")) {

        return;
    }

    const auto active_target =
        active_include->target;

    string_table active_strings;

    preprocessor_v2_failure
        active_preprocessing_failure;

    semantic_preprocessor_v2
        active_input{
            active_files,
            active_view,
            active_configuration,
            active_strings,
            &active_preprocessing_failure};

    if (!tests.expect(
            succeeded(
                active_input.start(
                    active_root)),
            "start PREPROCESSOR-V2 active include replay")) {

        return;
    }

    identity_space active_identities{
        active_strings};

    graph active_graph;

    parser_v2_failure
        active_parser_failure;

    header_parser_v2 active_parser{
        active_input,
        active_identities,
        active_graph,
        &active_parser_failure};

    if (!tests.expect(
            succeeded(
                active_parser.parse()) &&
            active_input.finished(),
            "PREPROCESSOR-V2 active include reaches Header Parser V2")) {

        return;
    }

    if (!tests.expect(
            succeeded(
                active_files.
                    finalize_dependency_topology()),
            "finalize PREPROCESSOR-V2 active dependency topology")) {

        return;
    }

    const auto active_dependencies =
        active_files.dependencies(
            active_root);

    tests.expect(
        active_dependencies.size() == 1 &&
        active_dependencies[0] ==
            active_target &&
        active_strings.find(
            "Included") &&
        active_strings.find(
            "Root") &&
        active_graph.find_type(
            active_identities.find(
                active_identities.root(),
                active_strings.find(
                    "Included"),
                identity_kind::type)) &&
        active_graph.find_type(
            active_identities.find(
                active_identities.root(),
                active_strings.find(
                    "Root"),
                identity_kind::type)),
        "active include publishes dependency and semantic target");

    // Inactive existing include: physical preparation is allowed, but semantic
    // replay must neither publish the edge nor allocate the target's spellings.
    const temporary_source unused{
        "preprocessor_v2_unused_leaf",
        "struct Unused { int Hidden; };\n"};

    const auto unused_name =
        unused.path().
            filename().
            string();

    const std::string inactive_text =
        "#ifdef NEVER\n"
        "#include \"" +
        unused_name +
        "\"\n"
        "#endif\n"
        "struct Keep { int X; };\n";

    const temporary_source inactive_root_source{
        "preprocessor_v2_inactive_root",
        inactive_text};

    file_context inactive_files;
    file_id inactive_root;

    if (!tests.expect(
            succeeded(
                inactive_files.resolve(
                    inactive_root_source.path(),
                    file_kind::header,
                    inactive_root)) &&
            inactive_root,
            "resolve PREPROCESSOR-V2 inactive root")) {

        return;
    }

    preprocessor_configuration
        inactive_configuration;

    inactive_configuration.root_directory =
        inactive_root_source.path().
            parent_path();

    prepared_include_closure_v2
        inactive_closure;

    const std::array<file_id, 1>
        inactive_roots{
            inactive_root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    inactive_files,
                    inactive_roots,
                    inactive_configuration,
                    inactive_closure,
                    &preparation_failure)) &&
            inactive_closure.file_count() == 2,
            "prepare speculative inactive include target")) {

        return;
    }

    string_table inactive_strings;

    preprocessor_v2_failure
        inactive_preprocessing_failure;

    semantic_preprocessor_v2
        inactive_input{
            inactive_files,
            inactive_closure.view(),
            inactive_configuration,
            inactive_strings,
            &inactive_preprocessing_failure};

    if (!tests.expect(
            succeeded(
                inactive_input.start(
                    inactive_root)),
            "start PREPROCESSOR-V2 inactive replay")) {

        return;
    }

    identity_space inactive_identities{
        inactive_strings};

    graph inactive_graph;

    parser_v2_failure
        inactive_parser_failure;

    header_parser_v2 inactive_parser{
        inactive_input,
        inactive_identities,
        inactive_graph,
        &inactive_parser_failure};

    if (!tests.expect(
            succeeded(
                inactive_parser.parse()) &&
            inactive_input.finished() &&
            succeeded(
                inactive_files.
                    finalize_dependency_topology()),
            "inactive prepared include is skipped semantically")) {

        return;
    }

    tests.expect(
        inactive_files.dependencies(
            inactive_root).empty() &&
        !inactive_strings.find(
            "Unused") &&
        inactive_strings.find(
            "Keep") &&
        inactive_graph.find_type(
            inactive_identities.find(
                inactive_identities.root(),
                inactive_strings.find(
                    "Keep"),
                identity_kind::type)),
        "inactive include publishes no edge and allocates no target strings");

    // Active missing include: physical preparation succeeds, semantic execution
    // is the point where absence becomes a real error.
    const auto nonce =
        std::chrono::steady_clock::now().
            time_since_epoch().
            count();

    const auto missing_name =
        "__server_engine_v4_active_missing_v2_" +
        std::to_string(
            nonce) +
        ".hpp";

    const std::string missing_text =
        "#include \"" +
        missing_name +
        "\"\n"
        "struct NeverReached { int X; };\n";

    const temporary_source missing_root_source{
        "preprocessor_v2_missing_root",
        missing_text};

    file_context missing_files;
    file_id missing_root;

    if (!tests.expect(
            succeeded(
                missing_files.resolve(
                    missing_root_source.path(),
                    file_kind::header,
                    missing_root)) &&
            missing_root,
            "resolve PREPROCESSOR-V2 active missing root")) {

        return;
    }

    preprocessor_configuration
        missing_configuration;

    missing_configuration.root_directory =
        missing_root_source.path().
            parent_path();

    prepared_include_closure_v2
        missing_closure;

    const std::array<file_id, 1>
        missing_roots{
            missing_root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    missing_files,
                    missing_roots,
                    missing_configuration,
                    missing_closure,
                    &preparation_failure)),
            "physical preparation tolerates active-capable missing candidate")) {

        return;
    }

    string_table missing_strings;

    preprocessor_v2_failure
        missing_failure;

    semantic_preprocessor_v2
        missing_input{
            missing_files,
            missing_closure.view(),
            missing_configuration,
            missing_strings,
            &missing_failure};

    tests.expect(
        !succeeded(
            missing_input.start(
                missing_root)) &&
        missing_failure.kind ==
            preprocessor_v2_failure_kind::
                active_include_missing &&
        missing_files.dependencies(
            missing_root).empty(),
        "active missing include fails only during semantic preprocessing");
}


// HEADER-V2-PRAGMA-ONCE-29: test the existing V2 streaming implementation.
// Do not move #pragma handling into Header grammar or physical preparation.
// HEADER-V2-SEMANTIC-ONCE-01: verify macro-free per-root pragma reuse and
// active-macro fallback without altering the default preprocessor API.
void test_header_v2_semantic_once_01(test_state& tests) {
    const temporary_source shared{
        "semantic_once_01_shared",
        "#pragma once\nstruct Once01Shared { int Value; };\n"};
    const auto filename = shared.path().filename().string();
    const temporary_source first{
        "semantic_once_01_first",
        "#include \"" + filename + "\"\nstruct Once01First { int X; };\n"};
    const temporary_source second{
        "semantic_once_01_second",
        "#include \"" + filename + "\"\nstruct Once01Second { int X; };\n"};
    const temporary_source macros{
        "semantic_once_01_macros",
        "#define ACTIVE_01\n#include \"" + filename +
        "\"\nstruct Once01Macro { int X; };\n"};

    file_context files;
    file_id r1, r2, rm;
    if (!tests.expect(
            succeeded(files.resolve(first.path(), file_kind::header, r1)) &&
            succeeded(files.resolve(second.path(), file_kind::header, r2)) &&
            succeeded(files.resolve(macros.path(), file_kind::header, rm)),
            "SEMANTIC-ONCE-01 resolve roots")) return;
    const std::array<file_id, 3> roots{r1, r2, rm};
    preprocessor_configuration cfg;
    cfg.root_directory = first.path().parent_path();
    prepared_include_closure_v2 closure;
    prepared_include_failure_v2 physical_failure;
    if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            files, roots, cfg, closure, &physical_failure)),
            "SEMANTIC-ONCE-01 physical closure")) return;

    const auto* p1 = closure.view().file(r1);
    if (!tests.expect(p1 && p1->includes.size() == 1 &&
            p1->includes[0].target,
            "SEMANTIC-ONCE-01 prepared leaf")) return;
    const auto leaf = p1->includes[0].target;
    struct state final {
        file_id leaf{};
        bool ready = false;
        unsigned replays = 0;
    } cache{leaf};

    string_table strings;
    preprocessor_v2_failure failure;
    semantic_preprocessor_v2 input{
        files, closure.view(), cfg, strings, &failure};
    const auto callback = +[](void* ptr, file_id file,
            semantic_preprocessor_v2::semantic_once_result& result) noexcept
            -> server_status {
        auto& self = *static_cast<state*>(ptr);
        if (self.ready && file.value() == self.leaf.value()) {
            result.reused = true;
            ++self.replays;
        }
        return server_status::success;
    };
    if (!tests.expect(succeeded(input.configure_semantic_once(
            &cache, callback, files.size())),
            "SEMANTIC-ONCE-01 enable guarded replay")) return;

    const auto scan = [&](file_id root, std::size_t expected,
                          std::string_view label) {
        auto status = input.start(root);
        std::size_t structs = 0;
        while (succeeded(status) && !input.finished()) {
            const auto* token = input.current();
            if (token == nullptr) break;
            if (token->kind == token_kind::kw_struct) ++structs;
            status = input.advance();
        }
        return tests.expect(succeeded(status) && input.finished() &&
            structs == expected, label);
    };

    if (!scan(r1, 2, "SEMANTIC-ONCE-01 first root parses leaf")) return;
    const auto completed = input.semantic_once_completed();
    if (!tests.expect(leaf.value() < completed.size() &&
            completed[leaf.value()] == 1,
            "SEMANTIC-ONCE-01 clean pragma leaf eligible")) return;
    cache.ready = true;
    if (!scan(r2, 1, "SEMANTIC-ONCE-01 second root reuses leaf")) return;
    if (!tests.expect(cache.replays == 1,
            "SEMANTIC-ONCE-01 successful replay callback")) return;
    if (!scan(rm, 2, "SEMANTIC-ONCE-01 active macro forces replay")) return;
    if (!tests.expect(cache.replays == 1 &&
            input.semantic_once_completed()[leaf.value()] == 2,
            "SEMANTIC-ONCE-01 macro-dependent fallback")) return;
    scan(r1, 1, "SEMANTIC-ONCE-01 once reset and replay restored");
    tests.expect(cache.replays == 2,
        "SEMANTIC-ONCE-01 later macro-free root uses cache");
}

void test_header_v2_pragma_once_29(test_state& tests) {
    const auto check_stream = [&tests](
        const std::filesystem::path& path,
        std::size_t expected_structs,
        bool expected_valid,
        std::string_view label) {

        file_context files;
        file_id root;
        if (!tests.expect(
                succeeded(files.resolve(path, file_kind::header, root)) &&
                    root,
                "PRAGMA-ONCE-29 resolve root")) return;

        preprocessor_configuration configuration;
        configuration.root_directory = path.parent_path();
        prepared_include_closure_v2 closure;
        prepared_include_failure_v2 physical_failure;
        const std::array<file_id, 1> roots{root};
        if (!tests.expect(
                succeeded(prepare_header_include_closure_v2(
                    files, roots, configuration, closure, &physical_failure)),
                "PRAGMA-ONCE-29 prepare physical closure")) return;

        string_table strings;
        preprocessor_v2_failure preprocessor_failure;
        semantic_preprocessor_v2 input{
            files, closure.view(), configuration, strings,
            &preprocessor_failure};

        // Reusing the same V2 input verifies that once state is per start().
        for (int replay = 0; replay < 2; ++replay) {
            server_status status = input.start(root);
            std::size_t struct_count = 0;
            while (succeeded(status) && !input.finished()) {
                const auto* current = input.current();
                if (!tests.expect(current != nullptr,
                        "PRAGMA-ONCE-29 valid current token")) return;
                if (current->kind == token_kind::kw_struct)
                    ++struct_count;
                status = input.advance();
            }

            if (expected_valid) {
                tests.expect(succeeded(status) && input.finished() &&
                        struct_count == expected_structs, label);
            } else {
                tests.expect(!succeeded(status) &&
                        preprocessor_failure.kind ==
                            preprocessor_v2_failure_kind::unsupported_directive,
                        label);
            }
        }
    };

    // Two spellings of the same physical Header must emit its tokens once.
    const temporary_source shared{
        "v2_once29_shared",
        "#pragma once // trailing comment\n"
        "struct Once29Leaf { int X; };\n"};
    const auto shared_name = shared.path().filename().string();
    const temporary_source root{
        "v2_once29_root",
        "#include \"" + shared_name + "\"\n"
        "#include \"./" + shared_name + "\"\n"
        "struct Once29Root { Once29Leaf* P; };\n"};
    check_stream(root.path(), 2, true,
        "PRAGMA-ONCE-29 duplicate canonical include skipped (both replays)");

    // A pragma in an inactive conditional must not suppress a second include.
    const temporary_source inactive{
        "v2_once29_inactive",
        "#ifdef NEVER_DEFINED_29\n#pragma once\n#endif\n"
        "struct Once29Inactive { int X; };\n"};
    const auto inactive_name = inactive.path().filename().string();
    const temporary_source inactive_root{
        "v2_once29_inactive_root",
        "#include \"" + inactive_name + "\"\n"
        "#include \"" + inactive_name + "\"\n"};
    check_stream(inactive_root.path(), 2, true,
        "PRAGMA-ONCE-29 inactive pragma does not suppress include");

    // A root can include itself safely once its pragma has been evaluated.
    const temporary_source self{"v2_once29_self", ""};
    {
        std::ofstream stream{self.path(), std::ios::binary | std::ios::trunc};
        if (!stream) throw std::runtime_error{"Cannot rewrite pragma once self test"};
        stream << "#pragma once\n#include \""
               << self.path().filename().string()
               << "\"\nstruct Once29Self { int X; };\n";
    }
    check_stream(self.path(), 1, true,
        "PRAGMA-ONCE-29 self include terminates");

    // The restricted frontend must still reject unsupported pragma operands.
    const temporary_source invalid{"v2_once29_invalid",
        "#pragma once extra\n"};
    check_stream(invalid.path(), 0, false,
        "PRAGMA-ONCE-29 unsupported pragma is diagnosed");
}

void test_graph_resolved_v2(
    test_state& tests) {

    string_table strings;
    identity_space identities{
        strings};

    string_id type_name;

    if (!tests.expect(
            succeeded(
                strings.intern(
                    "ResolvedIndexedType",
                    type_name)),
            "Graph resolved V2 interns test type name")) {

        return;
    }

    identity_ref type_identity;

    if (!tests.expect(
            succeeded(
                identities.resolve(
                    identities.root(),
                    type_name,
                    identity_kind::type,
                    type_identity)) &&
            type_identity,
            "Graph resolved V2 creates type WHO")) {

        return;
    }

    std::vector<string_id>
        member_names;

    std::vector<member_record>
        members;

    graph G;

    type_handle type;

    if (!tests.expect(
            succeeded(
                G.declare_record(
                    type_identity,
                    graph_record_kind::
                        struct_type,
                    type)) &&
            type,
            "Graph resolved V2 declares test record")) {

        return;
    }

    const auto int_type =
        G.intrinsic(
            intrinsic_type::
                signed_int);

    try {
        member_names.reserve(128);
        members.reserve(128);
    }
    catch (...) {
        (void)tests.expect(
            false,
            "Graph resolved V2 reserves member vectors");
        return;
    }

    for (std::uint32_t index = 0;
         index < 128;
         ++index) {

        const auto spelling =
            std::string{"Member"} +
            std::to_string(index);

        string_id name;

        if (!tests.expect(
                succeeded(
                    strings.intern(
                        spelling,
                        name)) &&
                name,
                "Graph resolved V2 interns member name")) {

            return;
        }

        member_names.push_back(
            name);

        members.push_back({
            name,
            int_type,
            graph_member_access::
                public_access,
            {},
        });
    }

    if (!tests.expect(
            succeeded(
                G.define_resolved_record(
                    type,
                    graph_record_kind::
                        struct_type,
                    members)),
            "Graph resolved V2 commits resolved record")) {

        return;
    }

    const auto first =
        G.find_member(
            type,
            member_names[0]);

    const auto middle =
        G.find_member(
            type,
            member_names[63]);

    const auto last =
        G.find_member(
            type,
            member_names[127]);

    if (!tests.expect(
            first &&
            first.value() == 0 &&
            middle &&
            middle.value() == 63 &&
            last &&
            last.value() == 127,
            "Graph resolved V2 member-name index returns local positions")) {

        return;
    }

    type_ref pointer;

    if (!tests.expect(
            succeeded(
                G.derive_resolved(
                    G.named(type),
                    derived_type_kind::pointer,
                    0,
                    pointer)) &&
            pointer,
            "Graph resolved V2 canonicalizes resolved derived type")) {

        return;
    }

    string_id object_name;
    identity_ref object_identity;
    object_handle object;

    if (!tests.expect(
            succeeded(
                strings.intern(
                    "ResolvedIndexedObject",
                    object_name)) &&
            succeeded(
                identities.resolve(
                    identities.root(),
                    object_name,
                    identity_kind::object,
                    object_identity)) &&
            succeeded(
                G.add_resolved_object(
                    object_identity,
                    G.named(type),
                    object)) &&
            object,
            "Graph resolved V2 commits resolved object")) {

        return;
    }

    graph_delta delta;

    type_handle delta_type;

    if (!tests.expect(
            succeeded(
                delta.declare_record(
                    type_identity,
                    graph_record_kind::
                        struct_type,
                    delta_type)) &&
            delta_type &&
            succeeded(
                delta.define_resolved_record(
                    delta_type,
                    graph_record_kind::
                        struct_type,
                    members)),
            "Graph delta resolved V2 commits record")) {

        return;
    }

    const auto delta_middle =
        delta.find_member(
            delta_type,
            member_names[63]);

    type_ref delta_pointer;
    object_handle delta_object;

    if (!tests.expect(
            delta_middle &&
            delta_middle.value() == 63 &&
            succeeded(
                delta.derive_resolved(
                    delta.named(
                        delta_type),
                    derived_type_kind::pointer,
                    0,
                    delta_pointer)) &&
            delta_pointer &&
            succeeded(
                delta.add_resolved_object(
                    object_identity,
                    delta.named(
                        delta_type),
                    delta_object)) &&
            delta_object,
            "Graph delta resolved V2 uses local index and resolved producers")) {

        return;
    }
}




// HEADER-V2-DIFFERENTIAL-01: test-only independent old/V2 oracle.
// Never compare physical handles, local intern IDs or allocation order.
[[nodiscard]] std::string differential_identity(
    const identity_space& ids, const string_table& strings,
    identity_ref id) {
    if (!id) return "<invalid-identity>";
    if (id == ids.root()) return "::";
    identity_record rec;
    if (!ids.record(id, rec)) return "<unknown-identity>";
    return differential_identity(ids, strings, rec.parent) +
        std::string{strings.get(rec.name)} +
        (id.kind() == identity_kind::namespace_scope ? "::" : "");
}

[[nodiscard]] std::string differential_type(
    const graph& G, const identity_space& ids,
    const string_table& strings, type_ref type, unsigned depth = 0) {
    if (depth > 128) return "<type-depth-limit>";
    intrinsic_type intrinsic;
    if (G.intrinsic(type, intrinsic))
        return "intrinsic(" + std::to_string(static_cast<unsigned>(intrinsic)) + ")";
    if (type.kind() == type_ref_kind::named) {
        // Named type_ref payload is a semantic WHO slot, not a WHERE.
        const auto who = ids.at_slot(type.payload());
        return "named(" + differential_identity(ids, strings, who) + ")";
    }
    derived_type_record derived;
    if (G.derived(type, derived))
        return "derived(" + std::to_string(static_cast<unsigned>(derived.kind)) +
            "," + std::to_string(derived.payload) + "," +
            differential_type(G, ids, strings, derived.child, depth + 1) + ")";
    return "<invalid-type>";
}

[[nodiscard]] std::vector<std::string> differential_projection(
    const graph& G, const identity_space& ids,
    const string_table& strings) {
    std::vector<std::string> result;
    // Semantic identity is the primary key. WHERE allocation of forward
    // declarations differs intentionally between production and V2.
    for (std::uint32_t slot = 2; slot <= ids.size(); ++slot) {
        const auto id = ids.at_slot(slot);
        if (!id || id.kind() != identity_kind::type) continue;
        const auto name = differential_identity(ids, strings, id);
        result.push_back("who:" + name);
        const auto handle = G.find_type(id);
        const auto* entry = G.find(handle);
        if (entry == nullptr || !entry->defined()) continue;
        result.push_back("record:" + name + ":" +
            std::to_string(static_cast<unsigned>(entry->kind)) + ":" +
            std::to_string(static_cast<unsigned>(entry->record_kind)));
        result.push_back("polymorphic:" + name + ":" +
            (entry->polymorphic() ? "1" : "0"));
        for (const auto& base : G.bases(handle)) {
            result.push_back("base:" + name + ":" +
                differential_identity(ids, strings, base.type) + ":" +
                std::to_string(static_cast<unsigned>(base.access)) + ":" +
                std::to_string(static_cast<unsigned>(base.flags)));
        }
        const auto members = G.members(handle);
        for (std::size_t i = 0; i < members.size(); ++i) {
            const auto& member = members[i];
            std::string line = "member:" + name + ":" +
                std::string{strings.get(member.name)} + ":" +
                differential_type(G, ids, strings, member.type) + ":" +
                std::to_string(static_cast<unsigned>(member.access));
            const auto index = G.find_member(handle, member.name);
            const auto* construction = G.construction(handle, index);
            if (construction != nullptr) {
                line += ":init=" +
                    std::to_string(static_cast<unsigned>(construction->kind)) +
                    ":" + std::to_string(construction->bits()) +
                    ":" + std::to_string(construction->operand);
            } else {
                line += ":init=<missing>";
            }
            result.push_back(std::move(line));
        }
    }
    // HEADER-V2-NESTED-CONSTRUCTOR-10: include path-keyed constructor
    // overrides. Matching member layout alone would miss these semantics.
    for (const auto& item : G.constructor_defaults.entries()) {
        result.push_back("constructor-default:" +
            differential_identity(ids, strings, item.owner) + ":" +
            std::string{strings.get(item.path)} + ":" +
            std::to_string(static_cast<unsigned>(item.value.kind)) + ":" +
            std::to_string(item.value.bits()) + ":" +
            std::to_string(item.value.operand));
    }
    std::sort(result.begin(), result.end());
    return result;
}

void test_header_v2_differential_01(test_state& tests) {
    struct fixture { const char* id; const char* source; bool success; };

    // HEADER-V2-MEMBER-INDEX-06: cross the 32-member linear/hash threshold
    // and the 128-slot rehash boundary; exercise the same member index from
    // declaration duplicate checks and constructor target lookup.
    std::string indexed_fields = "struct Indexed { ";
    for (int i = 0; i < 160; ++i) {
        indexed_fields += "int M" + std::to_string(i) + "; ";
    }
    indexed_fields += "Indexed() { ";
    for (int i = 159; i >= 0; --i) {
        indexed_fields += "M" + std::to_string(i) + " = " +
            std::to_string(i + 1) + "; ";
    }
    indexed_fields += "} };";

    std::string indexed_forward = "struct Forward { Forward() : ";
    for (int i = 0; i < 96; ++i) {
        if (i != 0) indexed_forward += ", ";
        indexed_forward += "M" + std::to_string(i) + "(" +
            std::to_string(i + 1) + ")";
    }
    indexed_forward += " {} ";
    for (int i = 0; i < 96; ++i) {
        indexed_forward += "int M" + std::to_string(i) + "; ";
    }
    indexed_forward += "};";
    const fixture fixtures[] = {
        // HEADER-V2-REAL-LITERAL-11: OLD real normalization is IEEE-754
        // binary64 even for float member targets (Runtime handles narrowing).
        {"real-field-initializers", "struct R { double A = 0.0; double B = -0.0; float C = 1.25; double D = 2.5e3; };", true},
        {"real-constructor-ops", "struct R { double X; R() : X(0.0) { X = -3.5; } };", true},
        {"real-nested-constructor", "struct Leaf { double X; }; struct R { Leaf L; R() { L.X = -2.5e-3; } };", true},
        {"real-positive-unary", "struct R { double X = +1.5; };", true},
        {"real-invalid-suffix", "struct R { double X = 0.0ff; };", false},
        {"real-invalid-overflow", "struct R { double X = 1e9999; };", false},
        // HEADER-V2-NESTED-CONSTRUCTOR-10: OLD validates nested constructor
        // paths against the completed Type domain; G stores path-keyed defaults.
        {"nested-dot-scalar", "struct I { int X; }; struct R { I P; R() { P.X = 7; } };", true},
        {"nested-dot-forward-root", "struct I { int X; }; struct R { R() { P.X = 7; } I P; };", true},
        {"nested-array-index", "struct I { short X[3]; }; struct R { I P; R() { P.X[2] = 19; } };", true},
        {"nested-root-array", "struct I { int X; }; struct R { I P[2]; R() { P[1].X = 3; } };", true},
        {"nested-last-wins", "struct I { int X; }; struct R { I P; R() { P.X = 2; P.X = 9; } };", true},
        // HEADER-V2-DECLARATOR-09: parentheses change *type* precedence,
        // with old and V2 compared by named WHO, derived type and binding.
        {"group-ref-array-ctor", "struct R { short (&ADR)[6]; short _ADR[6]; R() : ADR(_ADR) {} };", true},
        {"group-ref-array-ctor-before", "struct R { R() : ADR(_ADR) {} short (&ADR)[6]; short _ADR[6]; };", true},
        {"group-ref-array-default", "struct R { short _ADR[6]; short (&ADR)[6] = _ADR; };", true},
        {"group-ref-array-forward-default", "struct R { short (&ADR)[6] = _ADR; short _ADR[6]; };", true},
        {"group-ptr-array", "struct R { short (*ADR)[6]; short _ADR[6]; };", true},
        {"group-ref-array-bad-size", "struct R { short (&ADR)[6]; short _ADR[7]; R() : ADR(_ADR) {} };", false},
        {"group-array-of-references-invalid", "struct R { short &ADR[6]; };", false},
        // HEADER-V2-REFERENCE-08: OLD/V2 local binding oracle.
        {"reference-member-backward", "struct R { int OUT; int& IN = OUT; };", true},
        {"reference-member-forward", "struct R { int& IN = OUT; int OUT; };", true},
        {"reference-member-this", "struct R { int OUT; int& IN = this.OUT; };", true},
        {"reference-multi-forward", "struct R { int& A = OUT; int& B = OUT; int OUT; };", true},
        {"reference-self", "struct R { int& IN = IN; };", true},
        {"reference-ctor-forward", "struct R { R() : IN(OUT) {} int& IN; int OUT; };", true},
        {"reference-ctor-existing", "struct R { int OUT; int& IN; R() : IN(OUT) {} };", true},
        {"reference-ctor-body", "struct R { int OUT; int& IN; R() { IN = OUT; } };", true},
        {"reference-ctor-override", "struct R { int X; int Y; int& IN = X; R() : IN(Y) {} };", true},
        {"reference-ctor-forward-override", "struct R { R() : IN(Y) {} int& IN = X; int X; int Y; };", true},
        {"reference-incompatible", "struct R { int OUT; double& IN = OUT; };", false},
        {"reference-unknown", "struct R { int& IN = Missing; };", false},
        {"reference-nonref-ctor-name", "struct R { int X; int Y; R() : X(Y) {} };", false},
        // HEADER-V2-TYPEDEF-07: UnitProXL SDK byte and OLD alias folding.
        {"intrinsic-alias-byte", "typedef unsigned char byte; struct A { byte X; };", true},
        {"intrinsic-alias-chain", "typedef unsigned char byte; typedef byte octet; struct A { octet X; };", true},
        {"intrinsic-alias-namespace", "namespace N { typedef signed int Word; struct A { Word X; }; }", true},
        // HEADER-V2-BOOL-ZERO-12: OLD `false` / `nullptr` are ZERO,
        // whereas numeric 0 is an explicit unsigned integer constant.
        {"bool-false-default", "struct T { bool F = false; };", true},
        {"bool-false-braced", "struct T { bool F{false}; };", true},
        {"bool-false-ctor-list", "struct T { bool F; T() : F(false) {} };", true},
        {"bool-false-ctor-body", "struct T { bool F; T() { F = false; } };", true},
        {"bool-false-forward-ctor", "struct T { T() : F(false) {} bool F; };", true},
        {"bool-true-remains-one", "struct T { bool F = true; };", true},
        {"bool-numeric-zero-remains-integer", "struct T { bool F = 0; };", true},
        {"nullptr-pointer-default", "struct T { int *P = nullptr; };", true},
        {"nullptr-pointer-ctor-list", "struct T { int *P; T() : P(nullptr) {} };", true},
        {"plain-record", "struct A { int X; int Y; };", true},
        {"indexed-constructor-160", indexed_fields.c_str(), true},
        {"indexed-forward-96", indexed_forward.c_str(), true},
        // HEADER-V2-CONSTRUCTION-05: single token pass, constructor before/after fields.
        {"constructor-before-member", "struct A { A() : X(5) {} int X; };", true},
        {"constructor-after-member", "struct A { int X; A() : X(5) {} };", true},
        {"constructor-override-later-default", "struct A { A() : X(9) {} int X = 3; };", true},
        {"constructor-override-earlier-default", "struct A { int X = 3; A() : X(9) {} };", true},
        {"constructor-body-forward-last-wins", "struct A { A() : X(4) { X = 8; } int X = 1; };", true},
        {"constructor-body-existing-last-wins", "struct A { int X = 1; A() : X(4) { X = 8; } };", true},
        {"constructor-reordered-forward", "struct A { A() : Y(2), X(1) { Y = 3; } int X; int Y; };", true},
        {"constructor-mixed-declaration-order", "struct A { int X; A() : X(1), Y(2) {} int Y; };", true},
        {"namespace", "namespace N { struct A { int X; }; }", true},
        {"class-access", "class C { public: int X; private: int Y; };", true},
        {"array", "struct A { int M[2][3]; int* P; };", true},
        {"forward-definition", "struct A; struct A { int X; };", true},
        // HEADER-V2-PARITY-03: OLD intrinsic spelling combinations.
        {"integers", "struct T { signed S; unsigned U; short A; unsigned short B; long C; unsigned long D; long long E; unsigned long long F; };", true},
        {"signed-order", "struct T { long unsigned A; short signed B; long long unsigned C; };", true},
        {"character-types", "struct T { char A; signed char B; unsigned char C; wchar_t D; char8_t E; char16_t F; char32_t G; };", true},
        {"floating-types", "struct T { float A; double B; long double C; };", true},
        {"bool-and-cv", "struct T { bool A; const unsigned long B; volatile signed char C; };", true},
        {"msvc-int64", "struct T { __int64 A; signed __int64 B; unsigned __int64 C; };", true},
        {"intrinsic-method", "struct T { virtual unsigned long long F(unsigned short); operator unsigned long(); };", true},
        {"signed-unsigned-conflict", "struct T { signed unsigned int A; };", false},
        {"short-long-conflict", "struct T { short long A; };", false},
        {"three-longs", "struct T { long long long A; };", false},
        {"invalid-double-modifier", "struct T { unsigned double A; };", false},
        {"invalid-int64-modifier", "struct T { short __int64 A; };", false},
        {"invalid-char-modifier", "struct T { long char A; };", false},
        // HEADER-V2-PARITY-04: OLD's named operators have no member slots.
        {"operator-assignment", "struct Value { int data; Value& operator=(const Value&) & = default; Value& operator=(int); };", true},
        {"operator-assignment-qualified", "struct Value { Value& Value::operator=(int); };", true},
        {"operator-compound", "struct Value { Value& operator+=(int) & noexcept; Value& operator<<=(int); };", true},
        {"operator-logical-not", "struct Value { bool operator!() const &; bool operator!(void) && = delete; };", true},
        {"operator-subscript", "struct Value { int X; int& operator[](int) const & noexcept; };", true},
        {"operator-comparisons", "struct Value { bool Value::operator==(const Value&) const &; bool operator!=(int); bool operator<(int); bool operator>(int); bool operator<=(int); bool operator>=(int); };", true},
        {"operator-virtual", "struct Base { virtual bool operator==(int) = 0; }; struct Derived : Base { bool operator==(int) override; int X; };", true},
        {"operator-no-params", "struct Value { Value& operator=(); };", false},
        {"operator-multiple-params", "struct Value { bool operator==(int, int); };", false},
        {"operator-no-default-comparison", "struct Value { bool operator==(int) = default; };", false},
        {"operator-invalid-plus", "struct Value { int operator+(int); };", false},
        {"operator-logical-argument", "struct Value { bool operator!(int); };", false},
        {"operator-no-body", "struct Value { bool operator==(int) {} };", false},
        {"virtual-void", "struct A { virtual void Tick(); int X; };", true},
        {"virtual-pure", "struct A { virtual int Value() const noexcept = 0; };", true},
        {"nonvirtual-method", "struct A { void Tick(void); int X; };", true},
        {"parameters", "struct A { int Sum(int a, int b); int X; };", true},
        {"nested-parameter-parens", "struct A { int Apply(int (*callback)(int)); };", true},
        {"virtual-destructor", "struct A { virtual ~A() noexcept; int X; };", true},
        {"inherited-destructor", "struct A { virtual ~A(); }; struct B : A { ~B() override; };", true},
        {"override-method", "struct A { virtual int F(); }; struct B : A { int F() override; };", true},
        {"final-method", "struct A { virtual int F(); }; struct B : A { int F() final; };", true},
        {"override-final", "struct A { virtual int F(); }; struct B : A { int F() override final; };", true},
        {"noexcept-expression", "struct A { virtual int F(int x) noexcept(true); };", true},
        {"conversion-ref", "struct A { operator int() const & noexcept; };", true},
        {"conversion-rvalue-ref", "struct A { virtual operator int() && = 0; };", true},
        {"explicit-conversion", "struct A { explicit operator int() const; };", true},
        {"wrong-destructor", "struct A { ~B(); };", false},
        {"override-no-base", "struct A { int F() override; };", false},
        {"final-no-base", "struct A { int F() final; };", false},
        {"ordinary-ref-qualifier-unsupported", "struct A { int F() &; };", false},
        {"destructor-body", "struct A { ~A() {} };", false},
        {"conversion-parameter", "struct A { operator int(int x); };", false},
        {"conversion-default", "struct A { operator int() = default; };", false},
        {"derived-poly", "struct A { virtual int F(); }; struct B : A { int G(); int X; };", true},
        {"inherited-pure", "struct A { virtual int F(); }; struct B : A { int G() = 0; };", true},
        {"virtual-field", "struct A { virtual int X; };", false},
        {"pure-no-base", "struct A { int F() = 0; };", false},
        {"method-body", "struct A { virtual void F() {} };", false},
        {"duplicate-member", "struct A { int X; int X; };", false},
        {"unknown-type", "struct A { Missing X; };", false},
    };
    for (const auto& f : fixtures) {
        const temporary_source source{"header_v2_diff_01", f.source};
        // OLD context is entirely independent of the V2 context.
        string_table old_strings;
        identity_space old_ids{old_strings};
        graph old_graph;
        file_context old_files;
        lexical_generation old_lexical;
        file_id old_root;
        parser_failure old_failure;
        source_map old_sources;
        old_sources.set_build_acceleration_capture(true);
        preprocessor_configuration old_config;
        old_config.root_directory = source.path().parent_path();
        if (!prepare_root(tests, source.path(), old_files, old_lexical, old_root)) return;
        const auto old_status = parse_semantic_project(
            old_files, old_lexical, 1, old_config, old_strings,
            old_ids, old_graph, old_sources, &old_failure);

        string_table v2_strings;
        identity_space v2_ids{v2_strings};
        graph v2_graph;
        file_context v2_files;
        file_id v2_root;
        parser_v2_failure v2_failure;
        preprocessor_configuration v2_config;
        v2_config.root_directory = source.path().parent_path();
        if (!tests.expect(succeeded(v2_files.resolve(
                source.path(), file_kind::header, v2_root)) && v2_root,
                "DIFF resolve V2 fixture")) return;
        const std::array<file_id, 1> roots{v2_root};
        prepared_include_closure_v2 closure;
        prepared_include_failure_v2 preparation_failure;
        const auto prepared = prepare_header_include_closure_v2(
            v2_files, roots, v2_config, closure, &preparation_failure);
        if (!tests.expect(succeeded(prepared), "DIFF prepare V2 fixture")) return;
        preprocessor_v2_failure preprocessor_failure;
        semantic_preprocessor_v2 input{
            v2_files, closure.view(), v2_config, v2_strings, &preprocessor_failure};
        const auto started = input.start(v2_root);
        if (!tests.expect(succeeded(started), "DIFF start V2 fixture")) return;
        source_map v2_sources;
        v2_sources.set_build_acceleration_capture(true);
        if (!tests.expect(succeeded(v2_sources.reset(v2_files.size())),
                "DIFF reset V2 provenance")) return;
        if (!tests.expect(succeeded(v2_sources.begin_root(v2_root)),
                "DIFF begin V2 provenance root")) return;
        header_parser_v2 parser{input, v2_ids, v2_graph, &v2_failure};
        parser.set_provenance(&v2_sources);
        const auto v2_status = parser.parse();
        const auto context = std::string{"HEADER-V2-DIFFERENTIAL-01/"} + f.id;
        const bool old_ok = succeeded(old_status);
        const bool v2_ok = succeeded(v2_status);
        if (!tests.expect(old_ok == f.success, context + "/old oracle expectation")) continue;
        const auto fixture_id = std::string_view{f.id};
        if (fixture_id == "operator-no-body" || fixture_id == "destructor-body" || fixture_id == "method-body") {
            tests.expect(v2_ok, context + "/V2 accepts opaque function body");
            tests.expect(v2_graph.member_count() == 0,
                context + "/function body contributes no instance fields");
            continue;
        }
        if (!tests.expect(v2_ok == old_ok, context + "/outcome")) {
            std::cerr << context << " old-kind=" << static_cast<int>(old_failure.kind)
                      << " v2-kind=" << static_cast<int>(v2_failure.kind)
                      << " old-detail=" << old_failure.detail
                      << " v2-detail=" << v2_failure.detail << '\n';
            continue;
        }
        if (!old_ok) {
            // Common syntax/semantic categories are comparable, diagnostic text
            // is not yet part of the production API contract.
            const auto category = [](auto kind) {
                switch (static_cast<unsigned>(kind)) {
                default: return 0u;
                case 3: return 1u; // OLD syntax
                case 4: return 2u; // OLD semantic
                case 5: return 3u; // OLD unsupported
                }
            };
            const unsigned v2_category = static_cast<unsigned>(v2_failure.kind);
            const unsigned old_category = category(old_failure.kind);
            tests.expect(old_category == v2_category, context + "/category");
            tests.expect(old_failure.file == old_root && v2_failure.file == v2_root,
                context + "/source-file");
            tests.expect(old_failure.source.offset == v2_failure.source.offset &&
                old_failure.source.length == v2_failure.source.length,
                context + "/source-span");
            continue;
        }
        const auto old_view = differential_projection(old_graph, old_ids, old_strings);
        const auto v2_view = differential_projection(v2_graph, v2_ids, v2_strings);
        if (old_view != v2_view) {
            std::cerr << context << " Graph semantic mismatch\nOLD:\n";
            for (const auto& row : old_view) std::cerr << row << '\n';
            std::cerr << "V2:\n";
            for (const auto& row : v2_view) std::cerr << row << '\n';
        }
        tests.expect(old_view == v2_view, context + "/semantic-graph");

        if (!tests.expect(succeeded(v2_sources.end_root()),
                context + "/end-provenance-root")) continue;
        if (!tests.expect(succeeded(v2_sources.finalize(
                v2_files.size(), v2_ids, v2_graph)),
                context + "/finalize-provenance")) continue;

        // Compare canonical contributions, not just Graph counts. This also
        // checks the file where each Header declaration/definition originated.
        const auto old_items = old_sources.root(old_root);
        const auto new_items = v2_sources.root(v2_root);
        bool same_contributions = old_items.size() == new_items.size();
        if (same_contributions) {
            for (std::size_t i = 0; i < old_items.size(); ++i) {
                if (old_items[i].file != new_items[i].file ||
                    old_items[i].data.raw() != new_items[i].data.raw()) {
                    same_contributions = false;
                    break;
                }
            }
        }
        tests.expect(same_contributions, context + "/source-contributions");

        // Semantic dependency observations are root-owned and order-independent.
        const auto dependency_keys = [](auto entries) {
            std::vector<std::uint32_t> keys;
            for (const auto item : entries) keys.push_back(item.raw());
            std::sort(keys.begin(), keys.end());
            return keys;
        };
        const auto expected = dependency_keys(old_sources.root_dependencies(old_root));
        const auto actual = dependency_keys(v2_sources.root_dependencies(v2_root));
        tests.expect(expected == actual, context + "/semantic-dependencies");
    }
}

#include "header_v2_differential_02.inc"
#include "header_support_matrix_20261111.inc"
#include "header_literals_static_regressions.inc"
#include "header_template_regressions.inc"
#include "scalar_type_names_regressions.inc"


// HEADER-MULTI-BASE-01: only existing restricted syntax, now multiple bases.
void test_header_multi_base_01(test_state& tests) {
    const std::string accepted =
        "struct EmptyA {};\n"
        "struct EmptyB {};\n"
        "struct Data { int X; };\n"
        "struct Multi : EmptyA, protected EmptyB, public Data { int Y; };\n"
        "namespace N { struct Other : private EmptyA, Data { int Z; }; }\n";
    const temporary_source source{"header_multi_base_01", accepted};

    // OLD uses the production frontend, with an independent semantic arena.
    file_context old_files;
    lexical_generation old_lexical;
    file_id old_root;
    if (!prepare_root(tests, source.path(), old_files, old_lexical, old_root)) {
        return;
    }
    preprocessor_configuration config;
    config.root_directory = source.path().parent_path();
    string_table old_strings;
    identity_space old_ids{old_strings};
    graph old_graph;
    source_map old_map;
    parser_failure old_error;
    const auto old_status = parse_semantic_project(
        old_files, old_lexical, 1, config,
        old_strings, old_ids, old_graph, old_map, &old_error);

    // V2 uses a new file arena and independently prepared input.
    file_context new_files;
    file_id new_root;
    if (!tests.expect(succeeded(new_files.resolve(
            source.path(), file_kind::header, new_root)) && new_root,
            "MULTI-BASE-01 resolve V2 root")) {
        return;
    }
    prepared_include_closure_v2 closure;
    prepared_include_failure_v2 prepare_error;
    const std::array<file_id, 1> roots{new_root};
    if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            new_files, roots, config, closure, &prepare_error)),
            "MULTI-BASE-01 prepare V2 root")) {
        return;
    }
    string_table new_strings;
    identity_space new_ids{new_strings};
    graph new_graph;
    preprocessor_v2_failure pp_error;
    semantic_preprocessor_v2 input{
        new_files, closure.view(), config, new_strings, &pp_error};
    parser_v2_failure v2_error;
    const auto started = input.start(new_root);
    auto new_status = started;
    if (succeeded(started)) {
        header_parser_v2 parser{input, new_ids, new_graph, &v2_error};
        new_status = parser.parse();
    }
    if (!tests.expect(succeeded(old_status) && succeeded(new_status),
            "MULTI-BASE-01 OLD/V2 accept multiple bases")) {
        std::cerr << "MULTI-BASE-01 old=" << old_error.detail
                  << " new=" << v2_error.detail << '\n';
        return;
    }

    const auto check = [&](const string_table& strings,
                           const identity_space& ids,
                           const graph& G) {
        const auto id = ids.find(ids.root(), strings.find("Multi"), identity_kind::type);
        const auto h = G.find_type(id);
        const auto b = G.bases(h);
        return h && b.size() == 3 &&
            b[0].type == ids.find(ids.root(), strings.find("EmptyA"), identity_kind::type) &&
            b[1].type == ids.find(ids.root(), strings.find("EmptyB"), identity_kind::type) &&
            b[2].type == ids.find(ids.root(), strings.find("Data"), identity_kind::type) &&
            b[0].access == graph_member_access::public_access &&
            b[1].access == graph_member_access::protected_access &&
            b[2].access == graph_member_access::public_access &&
            G.find_member(h, strings.find("Y"));
    };
    tests.expect(check(old_strings, old_ids, old_graph) &&
                 check(new_strings, new_ids, new_graph),
        "MULTI-BASE-01 OLD/V2 canonical WHO, base order and access");

    const auto negative = [&](std::string_view text,
                              std::string_view name) {
        const temporary_source bad{"header_multi_base_negative", text};
        parser_failure old_failure;
        const auto old_result = parse_file(tests, bad.path(), old_failure);
        file_context v2_files;
        file_id root;
        if (!tests.expect(succeeded(v2_files.resolve(
                bad.path(), file_kind::header, root)) && root,
                "MULTI-BASE-01 negative fixture V2 resolve")) {
            return;
        }
        preprocessor_configuration cfg;
        cfg.root_directory = bad.path().parent_path();
        prepared_include_closure_v2 closure;
        prepared_include_failure_v2 preparation_failure;
        const std::array<file_id, 1> roots{root};
        if (!tests.expect(succeeded(prepare_header_include_closure_v2(
                v2_files, roots, cfg, closure, &preparation_failure)),
                "MULTI-BASE-01 negative fixture V2 prepare")) {
            return;
        }
        string_table symbols;
        identity_space ids{symbols};
        graph G;
        preprocessor_v2_failure pp_failure;
        semantic_preprocessor_v2 input{
            v2_files, closure.view(), cfg, symbols, &pp_failure};
        parser_v2_failure v2_failure;
        auto new_result = input.start(root);
        if (succeeded(new_result)) {
            header_parser_v2 parser{input, ids, G, &v2_failure};
            new_result = parser.parse();
        }
        const auto old_kind = old_failure.kind;
        const bool same_kind =
            (old_kind == parser_failure_kind::semantic &&
                v2_failure.kind == parser_v2_failure_kind::semantic) ||
            (old_kind == parser_failure_kind::unsupported &&
                v2_failure.kind == parser_v2_failure_kind::unsupported) ||
            (old_kind == parser_failure_kind::syntax &&
                v2_failure.kind == parser_v2_failure_kind::syntax);
        tests.expect(!succeeded(old_result) && !succeeded(new_result) &&
                     same_kind, name);
    };
    negative("struct A {}; struct X : A, A {};",
        "MULTI-BASE-01 OLD rejects duplicate direct bases");
    negative("struct A; struct X : A, A {};",
        "MULTI-BASE-01 OLD rejects incomplete bases");
    negative("struct A {}; struct X : virtual A {};",
        "MULTI-BASE-01 virtual bases remain unsupported");
}

void test_header_parser_v2_parity_02(
    test_state& tests) {

    const auto parse_v2 =
        [&](const std::string& text,
            string_table& strings,
            identity_space& identities,
            graph& G,
            parser_v2_failure& failure) {

            const temporary_source source{
                "header_v2_parity_02",
                text};

            file_context files;
            file_id root;

            if (!succeeded(
                    files.resolve(
                        source.path(),
                        file_kind::header,
                        root)) ||
                !root) {

                return server_status::io_error;
            }

            preprocessor_configuration
                configuration;

            configuration.root_directory =
                source.path().
                    parent_path();

            prepared_include_closure_v2
                closure;

            prepared_include_failure_v2
                preparation_failure;

            const std::array<file_id, 1>
                roots{root};

            const auto prepared =
                prepare_header_include_closure_v2(
                    files,
                    roots,
                    configuration,
                    closure,
                    &preparation_failure);

            if (!succeeded(prepared)) {
                return prepared;
            }

            preprocessor_v2_failure
                preprocessing_failure;

            semantic_preprocessor_v2 input{
                files,
                closure.view(),
                configuration,
                strings,
                &preprocessing_failure};

            const auto started =
                input.start(
                    root);

            if (!succeeded(started)) {
                return started;
            }

            header_parser_v2 parser{
                input,
                identities,
                G,
                &failure};

            return parser.parse();
        };

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "class C {\n"
                "public:\n"
                "    const int Value = 7;\n"
                "private:\n"
                "    volatile int Hidden{};\n"
                "};\n"
                "union U { int A; int B; };\n",
                strings,
                identities,
                G,
                failure);

        const auto c =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("C"),
                    identity_kind::type));

        const auto u =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("U"),
                    identity_kind::type));

        const auto* c_entry =
            G.find(c);

        const auto* u_entry =
            G.find(u);

        const auto value =
            G.find_member(
                c,
                strings.find("Value"));

        const auto hidden =
            G.find_member(
                c,
                strings.find("Hidden"));

        const auto a =
            G.find_member(
                u,
                strings.find("A"));

        const auto* value_member =
            G.member(
                c,
                value);

        const auto* hidden_member =
            G.member(
                c,
                hidden);

        const auto* union_member =
            G.member(
                u,
                a);

        const auto* value_initial =
            G.construction(
                c,
                value);

        const auto* hidden_initial =
            G.construction(
                c,
                hidden);

        tests.expect(
            succeeded(status) &&
            c_entry != nullptr &&
            c_entry->record_kind ==
                graph_record_kind::class_type &&
            u_entry != nullptr &&
            u_entry->record_kind ==
                graph_record_kind::union_type &&
            value_member != nullptr &&
            value_member->access ==
                graph_member_access::public_access &&
            hidden_member != nullptr &&
            hidden_member->access ==
                graph_member_access::private_access &&
            union_member != nullptr &&
            union_member->access ==
                graph_member_access::public_access &&
            value_initial != nullptr &&
            value_initial->kind ==
                construction_kind::unsigned_integer &&
            value_initial->bits() == 7 &&
            hidden_initial != nullptr &&
            hidden_initial->kind ==
                construction_kind::zero,
            "Header V2 class/union access, cv and integer member defaults");
    }

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct Arrays {\n"
                "    int Matrix[2][3];\n"
                "    int* Pointers[4];\n"
                "};\n",
                strings,
                identities,
                G,
                failure);

        const auto type =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("Arrays"),
                    identity_kind::type));

        const auto matrix =
            G.find_member(
                type,
                strings.find("Matrix"));

        const auto pointers =
            G.find_member(
                type,
                strings.find("Pointers"));

        const auto* matrix_member =
            G.member(
                type,
                matrix);

        const auto* pointers_member =
            G.member(
                type,
                pointers);

        derived_type_record
            matrix_outer;
        derived_type_record
            matrix_inner;
        derived_type_record
            pointer_array;
        derived_type_record
            pointer_element;

        tests.expect(
            succeeded(status) &&
            matrix_member != nullptr &&
            G.derived(
                matrix_member->type,
                matrix_outer) &&
            matrix_outer.kind ==
                derived_type_kind::bounded_array &&
            matrix_outer.payload == 2 &&
            G.derived(
                matrix_outer.child,
                matrix_inner) &&
            matrix_inner.kind ==
                derived_type_kind::bounded_array &&
            matrix_inner.payload == 3 &&
            pointers_member != nullptr &&
            G.derived(
                pointers_member->type,
                pointer_array) &&
            pointer_array.kind ==
                derived_type_kind::bounded_array &&
            pointer_array.payload == 4 &&
            G.derived(
                pointer_array.child,
                pointer_element) &&
            pointer_element.kind ==
                derived_type_kind::pointer,
            "Header V2 prepared numeric sidecar drives bounded array declarators");
    }

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct Managed {\n"
                "    int X = 1;\n"
                "    int Y{2};\n"
                "    Managed() : X(7) { Y = 9; }\n"
                "};\n",
                strings,
                identities,
                G,
                failure);

        const auto type =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("Managed"),
                    identity_kind::type));

        const auto x =
            G.find_member(
                type,
                strings.find("X"));

        const auto y =
            G.find_member(
                type,
                strings.find("Y"));

        const auto* x_initial =
            G.construction(
                type,
                x);

        const auto* y_initial =
            G.construction(
                type,
                y);

        tests.expect(
            succeeded(status) &&
            x_initial != nullptr &&
            x_initial->kind ==
                construction_kind::unsigned_integer &&
            x_initial->bits() == 7 &&
            y_initial != nullptr &&
            y_initial->kind ==
                construction_kind::unsigned_integer &&
            y_initial->bits() == 9,
            "Header V2 basic managed constructor overrides member defaults");
    }

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "class Forward;\n"
                "struct Forward { int X; };\n",
                strings,
                identities,
                G,
                failure);

        const auto type =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("Forward"),
                    identity_kind::type));

        tests.expect(
            succeeded(status) &&
            type,
            "Header V2 class/struct forward declarations share the non-union record family");
    }

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "union Conflict;\n"
                "struct Conflict { int X; };\n",
                strings,
                identities,
                G,
                failure);

        const auto identity =
            identities.find(
                identities.root(),
                strings.find("Conflict"),
                identity_kind::type);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid &&
            failure.kind ==
                parser_v2_failure_kind::semantic &&
            failure.detail ==
                "Header Parser V2 record key conflicts with prior declaration" &&
            identity &&
            !G.find_type(identity),
            "Header V2 rejects union/non-union key conflict before WHERE materialization");
    }

    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct Invalid { int A, B; };\n",
                strings,
                identities,
                G,
                failure);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid &&
            failure.kind ==
                parser_v2_failure_kind::unsupported &&
            failure.detail ==
                "Header Parser V2 multiple data declarators are not part of the current Header subset",
            "Header V2 does not silently expand beyond the old single-declarator member subset");
    }
}

void test_header_parser_v2_parity_01(
    test_state& tests) {

    const auto parse_v2 =
        [&](const std::string& text,
            string_table& strings,
            identity_space& identities,
            graph& G,
            parser_v2_failure& failure) {

            const temporary_source source{
                "header_v2_parity_01",
                text};

            file_context files;
            file_id root;

            if (!succeeded(
                    files.resolve(
                        source.path(),
                        file_kind::header,
                        root)) ||
                !root) {

                return server_status::io_error;
            }

            preprocessor_configuration
                configuration;

            configuration.root_directory =
                source.path().
                    parent_path();

            prepared_include_closure_v2
                closure;

            prepared_include_failure_v2
                preparation_failure;

            const std::array<file_id, 1>
                roots{root};

            const auto prepared =
                prepare_header_include_closure_v2(
                    files,
                    roots,
                    configuration,
                    closure,
                    &preparation_failure);

            if (!succeeded(prepared)) {
                return prepared;
            }

            preprocessor_v2_failure
                preprocessing_failure;

            semantic_preprocessor_v2 input{
                files,
                closure.view(),
                configuration,
                strings,
                &preprocessing_failure};

            const auto started =
                input.start(
                    root);

            if (!succeeded(started)) {
                return started;
            }

            header_parser_v2 parser{
                input,
                identities,
                G,
                &failure};

            return parser.parse();
        };

    // Forward declaration establishes WHO only. A definition appears before B,
    // therefore stable WHERE order must be A then B.
    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct B;\n"
                "struct A { B* Value; };\n"
                "struct B { int X; };\n",
                strings,
                identities,
                G,
                failure);

        const auto a_identity =
            identities.find(
                identities.root(),
                strings.find("A"),
                identity_kind::type);

        const auto b_identity =
            identities.find(
                identities.root(),
                strings.find("B"),
                identity_kind::type);

        const auto a =
            G.find_type(
                a_identity);

        const auto b =
            G.find_type(
                b_identity);

        const auto value =
            G.find_member(
                a,
                strings.find(
                    "Value"));

        const auto* value_record =
            G.member(
                a,
                value);

        derived_type_record
            pointer;

        type_handle referent;

        tests.expect(
            succeeded(status) &&
            a_identity &&
            b_identity &&
            a &&
            b &&
            a.value() <
                b.value() &&
            value_record != nullptr &&
            G.derived(
                value_record->type,
                pointer) &&
            pointer.kind ==
                derived_type_kind::pointer &&
            G.named(
                pointer.child,
                referent) &&
            referent == b,
            "Header V2 forward declaration preserves WHO without early WHERE");
    }

    // WHO exists, but direct storage still requires a defined WHERE.
    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct B;\n"
                "struct A { B Value; };\n",
                strings,
                identities,
                G,
                failure);

        const auto b_identity =
            identities.find(
                identities.root(),
                strings.find("B"),
                identity_kind::type);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid &&
            failure.kind ==
                parser_v2_failure_kind::
                    semantic &&
            failure.detail ==
                "Header Parser V2 incomplete type cannot be stored by value" &&
            b_identity &&
            !G.find_type(
                b_identity),
            "Header V2 rejects incomplete by-value use without materializing B WHERE");
    }

    // A use before any declaration has neither semantic WHO nor WHERE.
    {
        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                "struct A { B Value; };\n"
                "struct B { int X; };\n",
                strings,
                identities,
                G,
                failure);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid &&
            failure.kind ==
                parser_v2_failure_kind::
                    semantic &&
            failure.detail ==
                "Header Parser V2 named type is unknown",
            "Header V2 rejects named type use before WHO declaration");
    }

    // Exercise both duplicate-detector modes: the 33rd member promotes the
    // record-local scan to an ephemeral hash set, then a late duplicate must
    // still be rejected exactly.
    {
        std::string text{
            "struct Many {\n"};

        for (std::size_t index = 0;
             index < 40;
             ++index) {

            text +=
                "int M" +
                std::to_string(index) +
                ";\n";
        }

        text +=
            "int M17;\n"
            "};\n";

        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                text,
                strings,
                identities,
                G,
                failure);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid &&
            failure.kind ==
                parser_v2_failure_kind::
                    semantic &&
            failure.detail ==
                "Header Parser V2 data-member name is duplicated",
            "Header V2 record-local member set rejects duplicate after hash promotion");
    }

    // A large unique record must survive the same promotion with no false hit.
    {
        std::string text{
            "struct Wide {\n"};

        for (std::size_t index = 0;
             index < 80;
             ++index) {

            text +=
                "int M" +
                std::to_string(index) +
                ";\n";
        }

        text +=
            "};\n";

        string_table strings;
        identity_space identities{
            strings};
        graph G;
        parser_v2_failure failure;

        const auto status =
            parse_v2(
                text,
                strings,
                identities,
                G,
                failure);

        const auto wide =
            G.find_type(
                identities.find(
                    identities.root(),
                    strings.find("Wide"),
                    identity_kind::type));

        tests.expect(
            succeeded(status) &&
            wide &&
            G.members(
                wide).size() == 80,
            "Header V2 record-local member set accepts unique wide record");
    }
}

void test_header_parser_v2_minimal(
    test_state& tests) {

    const temporary_source header{
        "header_parser_v2_minimal",
        "namespace A { struct B { int X; B* Next; }; }\n"};

    file_context files;
    file_id root;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    root)) &&
            root,
            "resolve Header Parser V2 minimal root")) {

        return;
    }

    preprocessor_configuration configuration;
    configuration.root_directory =
        header.path().
            parent_path();

    prepared_include_closure_v2 closure;
    prepared_include_failure_v2
        preparation_failure;

    const std::array<file_id, 1>
        roots{root};

    if (!tests.expect(
            succeeded(
                prepare_header_include_closure_v2(
                    files,
                    roots,
                    configuration,
                    closure,
                    &preparation_failure)),
            "prepare Header Parser V2 minimal physical input")) {

        return;
    }

    string_table strings;
    preprocessor_v2_failure
        preprocessing_failure;

    semantic_preprocessor_v2 input{
        files,
        closure.view(),
        configuration,
        strings,
        &preprocessing_failure};

    if (!tests.expect(
            succeeded(
                input.start(
                    root)),
            "start Header Parser V2 semantic preprocessing")) {

        return;
    }

    const auto string_count_after_start =
        strings.size();

    identity_space identities{
        strings};

    graph G;

    parser_v2_failure failure;

    header_parser_v2 parser{
        input,
        identities,
        G,
        &failure};

    if (!tests.expect(
            succeeded(
                parser.parse()) &&
            input.finished() &&
            strings.size() ==
                string_count_after_start,
            "Header Parser V2 consumes prepared preprocessing stream")) {

        return;
    }

    const auto namespace_name =
        strings.find("A");

    const auto record_name =
        strings.find("B");

    const auto first_member_name =
        strings.find("X");

    const auto second_member_name =
        strings.find("Next");

    const auto namespace_identity =
        identities.find(
            identities.root(),
            namespace_name,
            identity_kind::
                namespace_scope);

    const auto type_identity =
        identities.find(
            namespace_identity,
            record_name,
            identity_kind::type);

    const auto type =
        G.find_type(
            type_identity);

    const auto members =
        G.members(
            type);

    derived_type_record pointer;
    type_handle referent;

    tests.expect(
        namespace_name &&
        record_name &&
        first_member_name &&
        second_member_name &&
        namespace_identity &&
        type_identity &&
        type &&
        members.size() == 2 &&
        members[0].name ==
            first_member_name &&
        members[0].type ==
            G.intrinsic(
                intrinsic_type::signed_int) &&
        members[1].name ==
            second_member_name &&
        G.derived(
            members[1].type,
            pointer) &&
        pointer.kind ==
            derived_type_kind::pointer &&
        G.named(
            pointer.child,
            referent) &&
        referent == type,
        "Header Parser V2 preprocessing path preserves expected WHO/WHERE Graph");
}

void test_conversion_operators(test_state& tests) {
    const temporary_source header{"conversion_operators",
        "struct Target {};\n"
        "struct Value { int data; Value() : data(7) {}\n"
        "operator char*(); operator const char*() const;\n"
        "explicit operator bool() const noexcept;\n"
        "operator int&() &; operator double&&() &&;\n"
        "operator int* const*() const; operator Target() const;\n"
        "operator unsigned long(void) const; operator float() = delete; };\n"
        "struct Base { virtual operator bool() const = 0; };\n"
        "struct Derived : Base { operator bool() const override; };\n"};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, header.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
    (void)tests.expect(succeeded(status), "parse conversion operator declarations");
    (void)tests.expect(G.type_count() == 4 && G.member_count() == 1,
        "conversion operators do not introduce data members");

    for (const auto text : {
        "struct Bad { operator int(int argument); };",
        "struct Bad { operator Unknown(); };",
        "struct Bad { operator int[2](); };",
        "struct Bad { operator void&(); };",
        "struct Bad { operator int&*(); };",
        "struct Bad { operator int&&&(); };",
        "struct Bad { operator int() = default; };",
        "struct Bad { operator int() { return 1; } };",
        "struct Bad { operator int() override; };"}) {
        const temporary_source invalid{"invalid_conversion", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject invalid or unsupported conversion declarations");
    }
}

void test_assignment_operators(test_state& tests) {
    const temporary_source header{"assignment_operators",
        "struct Value { int data; Value() : data(7) {}\n"
        "Value& operator=(const char* value);\n"
        "Value& operator=(const Value&) & = default;\n"
        "Value& operator=(Value&&) noexcept = delete;\n"
        "void operator=(int); };\n"
        "struct Base { virtual Base& operator=(int) = 0; };\n"
        "struct Derived : Base { Base& operator=(int) override; };\n"};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, header.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
    (void)tests.expect(succeeded(status), "parse assignment operator declarations");
    (void)tests.expect(G.type_count() == 3 && G.member_count() == 1,
        "assignment declarations do not add data members");
    for (const auto text : {
        "struct Bad { Bad& operator=(); };",
        "struct Bad { Bad& operator=(void); };",
        "struct Bad { Bad& operator=(int, int); };",
        "struct Bad { Bad& operator=(int x = 1); };",
        "struct Bad { Bad& operator=(...); };",
        "struct Bad { Bad& operator=; };",
        "struct Bad { static Bad& operator=(int); };",
        "struct Bad { Bad& operator=(int) { return *this; } };",
        "struct Bad {}; Bad& operator=(int);",
        "struct Bad { Bad& operator+(int); };"}) {
        const temporary_source invalid{"invalid_assignment", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject invalid or unsupported assignment declarations");
    }
}

void test_compound_assignment_operators(test_state& tests) {
    for (const auto op : {"+=", "-=", "*=", "/=", "%=", "^=", "&=", "|=", "<<=", ">>="}) {
        const std::string declaration = std::string{"Value& operator"} + op;
        const temporary_source header{"compound_assignment",
            "struct Value { int data; " + declaration + "(const Value&) & noexcept; };\n"
            "struct Base { virtual int operator" + op + "(int) = 0; };\n"
            "struct Derived : Base { int operator" + op + "(int) override; };\n"};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, header.path(), files, lexical, root)) {
            return;
        }
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(
            files, lexical, 1, configuration, strings, identities, G, sources, &failure);
        (void)tests.expect(succeeded(status), "parse compound assignment declaration");
        (void)tests.expect(G.type_count() == 3 && G.member_count() == 1,
            "compound operators do not add data members");
        const temporary_source deleted{"deleted_compound",
            "struct Value { " + declaration + "(int) = delete; };"};
        (void)tests.expect(succeeded(parse_file(tests, deleted.path(), failure)),
            "deleted compound declaration accepted");
        for (const auto suffix : {"();", "(void);", "(int, int);", "(int x = 0);",
                                  "(...);", "(int) = default;", "(int) { return *this; }"}) {
            const temporary_source invalid{"invalid_compound",
                "struct Value { " + declaration + suffix + " };"};
            (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
                "reject invalid or unsupported compound declarations");
        }
    }
}

void test_logical_not_operator(test_state& tests) {
    const temporary_source header{"logical_not_operator",
        "struct Value { int data; Value& operator!(); };\n"
        "struct ConstValue { bool operator!() const & noexcept; };\n"
        "struct Rvalue { bool operator!(void) && = delete; };\n"
        "struct Base { virtual bool operator!() const = 0; };\n"
        "struct Derived : Base { bool operator!() const override; };\n"};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, header.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
    (void)tests.expect(succeeded(status), "parse logical-not declarations including reference return");
    (void)tests.expect(G.type_count() == 5 && G.member_count() == 1,
        "logical-not declarations add no data members");
    const auto base = G.find_type(identities.find(
        identities.root(), strings.find("Base"), identity_kind::type));
    const auto derived = G.find_type(identities.find(
        identities.root(), strings.find("Derived"), identity_kind::type));
    (void)tests.expect(base && derived && G.polymorphic(base) && G.polymorphic(derived),
        "virtual logical-not participates in polymorphic layout");
    for (const auto text : {
        "struct Bad { bool operator!(int); };",
        "struct Bad { bool operator!(void, int); };",
        "struct Bad { bool operator!(...); };",
        "struct Bad { bool operator!; };",
        "struct Bad { bool operator!() = default; };",
        "struct Bad { bool operator!() { return false; } };",
        "struct Bad { static bool operator!(); };",
        "struct Bad { bool operator!() override; };",
        "struct Bad { bool operator!() = 0; };",
        "bool operator!();"}) {
        const temporary_source invalid{"invalid_logical_not", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject invalid or unsupported logical-not declarations");
    }
}

void test_comparison_operators(test_state& tests) {
    for (const auto op : {"==", "!=", "<", ">", "<=", ">="}) {
        const std::string declaration = std::string{"bool Value::operator"} + op;
        const temporary_source header{"comparison_operator",
            "struct Value { int data; " + declaration + "(const Value&) const & noexcept; };\n"
            "struct Base { virtual bool operator" + op + "(int) const = 0; };\n"
            "struct Derived : Base { bool Derived::operator" + op + "(int) const override; };\n"};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, header.path(), files, lexical, root)) {
            return;
        }
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(
            files, lexical, 1, configuration, strings, identities, G, sources, &failure);
        (void)tests.expect(succeeded(status), "parse qualified and unqualified comparisons");
        (void)tests.expect(G.type_count() == 3 && G.member_count() == 1,
            "comparison declarations do not add data members");
        const auto derived = G.find_type(identities.find(
            identities.root(), strings.find("Derived"), identity_kind::type));
        (void)tests.expect(derived && G.polymorphic(derived), "qualified comparison retains virtual semantics");
        for (const auto suffix : {"();", "(void);", "(int, int);", "(int x = 0);",
                                  "(...);", "(int) = default;", "(int) { return true; }"}) {
            const temporary_source invalid{"invalid_comparison",
                "struct Value { " + declaration + suffix + " };"};
            (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
                "reject unsupported comparison declaration");
        }
    }
    parser_failure failure;
    for (const auto text : {
        "struct Value { bool Other::operator==(int); };",
        "struct Value { bool Value::Other::operator==(int); };",
        "struct Value { bool Value::method(int); };",
        "struct Value { static bool operator==(int); };",
        "struct Value {}; bool Value::operator==(int);"}) {
        const temporary_source invalid{"invalid_operator_qualifier", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject unrelated qualifier or unsupported operator scope");
    }
    const temporary_source compatible{"qualified_existing_operators",
        "struct Value { int data; Value& Value::operator=(int);\n"
        "int& Value::operator[](int); bool Value::operator!();\n"
        "Value& Value::operator&=(int); bool operator==(int) = delete; };"};
    (void)tests.expect(succeeded(parse_file(tests, compatible.path(), failure)),
        "same-record qualification works for previously supported named operators");
}

void test_subscript_operators(test_state& tests) {
    const temporary_source header{"subscript_operators",
        "struct Value { short data[32];\n"
        "short& operator[](int index);\n"
        "const short& operator[](int) const & noexcept;\n"
        "short operator[](unsigned int) && = delete; };\n"
        "struct Base { virtual short& operator[](int) = 0; };\n"
        "struct Derived : Base { short& operator[](int) override; };\n"};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, header.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
    (void)tests.expect(succeeded(status), "parse subscript operator declarations");
    (void)tests.expect(G.type_count() == 3 && G.member_count() == 1,
        "subscript declarations do not add instance data members");
    for (const auto text : {
        "struct Bad { int operator[(); };",
        "struct Bad { int operator[1](int); };",
        "struct Bad { int operator[]; };",
        "struct Bad { int operator[](); };",
        "struct Bad { int operator[](void); };",
        "struct Bad { int operator[](int, int); };",
        "struct Bad { int operator[](int x = 0); };",
        "struct Bad { int operator[](...) ; };",
        "struct Bad { int operator[](int) = default; };",
        "struct Bad { int operator[](int) { return 0; } };",
        "struct Bad { static int operator[](int); };",
        "int operator[](int);"}) {
        const temporary_source invalid{"invalid_subscript", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject malformed or unsupported subscript declarations");
    }
}

void test_enum_v4(test_state& tests) {
    const temporary_source header{"enum_v4",
        "enum Plain { First=-2, Second, Third, Last=20 };\n"
        "enum class Mode : unsigned char;\n"
        "enum class Mode : unsigned char { Off, On=7, Next };\n"
        "enum struct Other : unsigned short { On=9 };\n"
        "enum Wide { Big=4294967296, NextBig };\n"
        "namespace N { enum class State { Idle, Busy=11 }; enum Code { Good=3 }; }\n"
        "struct Outer { enum class Inner : unsigned short { Value=42 }; Inner v=Inner::Value; };\n"
        "struct Holder { Outer inner; Holder() { inner.v = Outer::Inner::Value; } };\n"
        "struct Data { Plain p; Mode m; Mode& ref; int code; N::State state;\n"
        "Data():p(Last),m(Mode::On),ref(m),code(First),state(N::State::Busy) {} };\n"};
    const temporary_source source{"enum_v4_source",
        "Data a; Data b; Mode top = Mode::Next; top=Mode::Off;\n"
        "Mode values[2]; values[1]=Mode::Next;\n"
        "a.p = Third; a.m = Mode::Off; a.ref = b.m;\n"
        "a.code = N::Code::Good; a.state = N::State::Idle;\n"
        "Outer nested; Outer::Inner standalone=Outer::Inner::Value;\n"};
    file_context files;
    lexical_generation lexical;
    file_id h, s;
    if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, h)) &&
        succeeded(files.resolve(source.path(), file_kind::source, s)), "resolve enum roots")) return;
    const std::array<file_id, 2> roots{h, s};
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    preprocessor_configuration configuration;
    parser_failure failure;
    const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
        strings, identities, G, sources, &failure, nullptr, nullptr, true);
    if (!tests.expect(succeeded(status), "PUBLISH parses enum/enum class/enum struct and Source values")) {
        std::cerr << "enum failure at " << failure.source.offset << ": " << failure.detail << '\n';
        return;
    }
    const auto plain = G.find_type(identities.find(identities.root(), strings.find("Plain"), identity_kind::type));
    const auto mode = G.find_type(identities.find(identities.root(), strings.find("Mode"), identity_kind::type));
    const auto wide = G.find_type(identities.find(identities.root(), strings.find("Wide"), identity_kind::type));
    (void)tests.expect(plain && mode && wide && G.find(mode)->kind == graph_type_kind::enumeration &&
        (G.find(mode)->flags & graph_enum_scoped) && G.find(mode)->enum_underlying() == intrinsic_type::unsigned_char,
        "enum remains a distinct scoped named type in G");
    const auto* second = G.construction(plain, G.find_member(plain, strings.find("Second")));
    const auto* next = G.construction(mode, G.find_member(mode, strings.find("Next")));
    const auto* next_big = G.construction(wide, G.find_member(wide, strings.find("NextBig")));
    (void)tests.expect(second && second->bits() == std::uint64_t(-1) && next && next->bits() == 8 &&
        next_big && next_big->bits() == 4294967297ULL, "enum literal and implicit increments preserve 64-bit values");
    (void)tests.expect(G.link_count() == 1 && G.initialization_count() == 6,
        "enum Source assignments and exact-type reference binding reach G");
    for (const auto text : {
        "Mode a; Other& b; b=a;",
        "Mode a; int& b; b=a;",
        "Mode a; a=1;",
        "Mode a; a=Other::On;",
        "int a; a=Mode::On;",
        "Mode a; a=On;",
        "Mode a; a.On=1;"}) {
        const temporary_source invalid_source{"invalid_enum_source", text};
        file_context bad_files;
        lexical_generation bad_lexical;
        file_id bh, bs;
        if (!tests.expect(succeeded(bad_files.resolve(header.path(), file_kind::header, bh)) &&
            succeeded(bad_files.resolve(invalid_source.path(), file_kind::source, bs)), "resolve invalid enum Source roots")) continue;
        const std::array<file_id, 2> bad_roots{bh, bs};
        if (!prepare_all_roots(tests, bad_files, bad_lexical, bad_roots)) continue;
        string_table bad_strings;
        identity_space bad_identities{bad_strings};
        graph bad_G;
        source_map bad_sources;
        const auto rejected = parse_semantic_project(bad_files, bad_lexical, 2, configuration,
            bad_strings, bad_identities, bad_G, bad_sources, &failure, nullptr, nullptr, true);
        if (!tests.expect(!succeeded(rejected), "reject incompatible enum Source values and references"))
            std::cerr << "accepted Source: " << text << '\n';
    }
    for (const auto text : {
        "enum class E : unsigned char { A=256 };",
        "enum E : unsigned int { A=-1 };",
        "enum E { A, A };",
        "enum E;",
        "enum E { A }; enum F { A };",
        "enum class E { A }; enum E { B };",
        "enum class E : int; enum class E : unsigned int { A };",
        "enum E { A }; enum E { B };",
        "struct E {}; enum E { A };",
        "enum E : double { A };",
        "enum E { A=18446744073709551615, B };",
        "enum E { A=-9223372036854775809 };",
        "enum E { A=1+2 };",
        "enum class E { A }; struct T { int x=E::A; };",
        "enum class E { A }; struct T { E e=1; };",
        "enum class E { A }; enum class F { A }; struct T { F x=E::A; };",
        "enum class E { A }; struct T { E x=A; };",
        "enum class E { A }; struct T { E e; int& r; T():r(e){} };"}) {
        const temporary_source invalid{"invalid_enum", text};
        file_context bad_files;
        lexical_generation bad_lexical;
        file_id root;
        if (!prepare_root(tests, invalid.path(), bad_files, bad_lexical, root)) continue;
        string_table bad_strings;
        identity_space bad_identities{bad_strings};
        graph bad_G;
        source_map bad_sources;
        const auto rejected = parse_semantic_project(bad_files, bad_lexical, 1, configuration,
            bad_strings, bad_identities, bad_G, bad_sources, &failure, nullptr, nullptr, true);
        if (!tests.expect(!succeeded(rejected), "reject invalid enum declaration or typed constant"))
            std::cerr << "accepted: " << text << '\n';
    }
}

void test_microsoft_int64(test_state& tests) {
    const temporary_source header{"microsoft_int64",
        "struct Wide { __int64 a; signed __int64 b; unsigned __int64 c;\n"
        "operator __int64() const; operator unsigned __int64() const; };\n"};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, header.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(
        files, lexical, 1, configuration, strings, identities, G, sources, &failure);
    (void)tests.expect(succeeded(status), "parse Microsoft int64 declarations and conversions");
    (void)tests.expect(G.type_count() == 1 && G.member_count() == 3,
        "Microsoft int64 members retained");
    const auto type = G.find_type(identities.find(identities.root(), strings.find("Wide"), identity_kind::type));
    if (type) {
        for (const auto name : {"a", "b", "c"}) {
            const auto member = G.find_member(type, strings.find(name));
            intrinsic_type intrinsic = intrinsic_type::none;
            const auto* record = G.member(type, member);
            (void)tests.expect(record && G.intrinsic(record->type, intrinsic) &&
                intrinsic == (std::string_view{name} == "c"
                    ? intrinsic_type::unsigned_long_long : intrinsic_type::signed_long_long),
                "Microsoft int64 maps to the correct signedness and width");
        }
    }
    for (const auto text : {
        "struct Bad { short __int64 value; };",
        "struct Bad { long __int64 value; };",
        "struct Bad { unsigned signed __int64 value; };",
        "struct Bad { __int64 int value; };"}) {
        const temporary_source invalid{"invalid_int64", text};
        (void)tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "reject invalid Microsoft int64 type combinations");
    }
}

void test_global_include_directories(test_state& tests) {
    const temporary_source shared{"global_header", "struct GlobalType {};\n"};
    const auto directory = shared.path().parent_path() / (shared.path().stem().string() + "_nested");
    std::filesystem::create_directory(directory);
    const auto root_path = directory / "root.h";
    {
        std::ofstream stream{root_path};
        stream << "#include <" << shared.path().filename().string() << ">\n";
    }
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (prepare_root(tests, root_path, files, lexical, root)) {
        preprocessor_configuration configuration;
        configuration.root_directory = shared.path().parent_path();
        configuration.include_directories = {"missing-directory", "."};
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        (void)tests.expect(succeeded(parse_semantic_project(
            files, lexical, 1, configuration, strings, identities, G, sources, &failure)) &&
            G.type_count() == 1,
            "nested header resolves relative global include directories from root Project base");
    }
    std::filesystem::remove(root_path);
    std::filesystem::remove(directory);
}

void test_header_name_diagnostics(
    test_state& tests) {

    const auto check =
        [&](std::string_view source,
            std::uint32_t expected_offset,
            std::uint32_t expected_length,
            std::string_view name) {

            lexical_stream stream;
            lexical_error error;

            const auto status =
                lexer::tokenize(
                    file_id{1},
                    source,
                    stream,
                    &error);

            tests.expect(
                status ==
                    server_status::
                        project_configuration_invalid,
                std::string{name} + " status");

            tests.expect(
                error.reason ==
                    lexical_error_reason::
                        unterminated_header_name,
                std::string{name} + " reason");

            tests.expect(
                error.offset ==
                    expected_offset &&
                error.length ==
                    expected_length,
                std::string{name} + " range");
        };

    check(
        "#include \"bad\n",
        9,
        4,
        "quoted unterminated include");

    check(
        "#include <bad\r\n",
        9,
        4,
        "angled unterminated include");
}

void test_conditional_entry_floor(
    test_state& tests) {

    string_table strings;
    preprocessor state{strings};
    preprocessor_configuration configuration;

    tests.expect(
        succeeded(
            initialize_preprocessor(
                configuration,
                strings,
                state)),
        "initialize directive executor");

    directive_executor executor{
        strings,
        state};

    const file_id file{1};

    tests.expect(
        succeeded(
            executor.enter_file(file)),
        "enter outer directive file");

    preprocessing_directive opening;
    opening.kind =
        directive_kind::ifndef;
    opening.range.file = file;
    opening.range.source = {
        0,
        5,
    };
    opening.identifier.name = {
        0,
        5,
    };

    directive_execution_result result;
    directive_execution_error error;

    tests.expect(
        succeeded(
            executor.execute(
                opening,
                "A_HPP",
                result,
                &error)),
        "open outer conditional");

    tests.expect(
        succeeded(
            executor.enter_file(file)),
        "enter recursive same-file directive entry");

    preprocessing_directive closing;
    closing.kind =
        directive_kind::endif;
    closing.range.file = file;
    closing.range.source = {
        0,
        5,
    };

    tests.expect(
        executor.execute(
            closing,
            "A_HPP",
            result,
            &error) ==
            server_status::
                project_configuration_invalid &&
        error.kind ==
            directive_execution_error_kind::
                unmatched_endif,
        "inner endif cannot close parent entry conditional");
}

[[nodiscard]] std::string nested_namespaces(
    std::size_t depth) {

    std::string source;

    for (std::size_t index = 0;
         index < depth;
         ++index) {

        source +=
            "namespace n" +
            std::to_string(index) +
            " {\n";
    }

    for (std::size_t index = 0;
         index < depth;
         ++index) {

        source += "}\n";
    }

    return source;
}

void test_parallel_include_preparation(test_state& tests) {
    std::vector<std::unique_ptr<temporary_source>> children;
    std::string text;
    for (int i = 0; i < 8; ++i) {
        children.push_back(std::make_unique<temporary_source>(
            "parallel_include_child", std::string{"#pragma once\n"} +
            (i == 0 ? "#define ENABLE_PREPARED\n" : "") + "struct Name" + std::to_string(i) + " {};\n"));
        if (i == 1) text += "#ifdef ENABLE_PREPARED\n";
        text += "#include \"" + children.back()->path().filename().string() + "\"\n";
        if (i == 1) text += "#endif\n";
    }
    const temporary_source invalid{"parallel_inactive_invalid", "/* unterminated"};
    text += "#ifdef NEVER_PREPARED\n#include \"" + invalid.path().filename().string() +
        "\"\n#include \"parallel_include_missing.h\"\n#endif\n";
    const temporary_source root{"parallel_include_root", text};
    file_context files;
    lexical_generation lexical;
    file_id root_id;
    if (!prepare_root(tests, root.path(), files, lexical, root_id)) return;
    preprocessor_configuration configuration;
    string_table strings;
    semantic_input_telemetry preparation;
    semantic_input input{files, lexical, configuration, strings, &preparation};
    for (int replay = 0; replay < 2; ++replay) {
        auto status = input.start(root_id, semantic_input_mode::header);
        std::size_t count = 0;
        while (succeeded(status) && !input.finished()) {
            semantic_token token;
            status = input.next(token);
            if (succeeded(status) && token.kind == token_kind::identifier) {
                tests.expect(strings.get(token.identifier) == "Name" + std::to_string(count),
                    "prepared includes preserve order and included macro effects");
                ++count;
            }
        }
        tests.expect(succeeded(status) && count == 8,
            "parallel preparation ignores inactive lexical errors and missing includes");
        tests.expect(files.size() == 9, "speculative includes do not create file identities");
        tests.expect(preparation.prepared_include_count == 8,
            "parallel snapshots are adopted once and reused on root replay");
    }
    parser_failure failure;
    const temporary_source active_invalid{"parallel_active_invalid",
        text + "#include \"" + invalid.path().filename().string() + "\"\n"};
    tests.expect(!succeeded(parse_file(tests, active_invalid.path(), failure)),
        "active speculative lexical failure remains an error");
    tests.expect(failure.kind == parser_failure_kind::lexical,
        "active speculative invalid bytes retain lexical diagnostics");
    const temporary_source active_missing{"parallel_active_missing",
        text + "#include \"parallel_include_missing.h\"\n"};
    tests.expect(!succeeded(parse_file(tests, active_missing.path(), failure)),
        "active speculative missing include remains an error");
    tests.expect(failure.kind == parser_failure_kind::preprocessing,
        "active speculative missing file retains preprocessing diagnostics");
}

void test_pragma_once_and_angled_includes(test_state& tests) {
    const temporary_source child{"pragma_once_child",
        "#pragma once // physical file guard\nVALUE\n"};
    const auto filename = child.path().filename().string();
    const temporary_source root{"pragma_once_root",
        "#include <" + filename + ">\n#include \"./" + filename + "\"\n"};

    file_context files;
    lexical_generation lexical;
    file_id root_id;
    if (!prepare_root(tests, root.path(), files, lexical, root_id)) {
        return;
    }
    preprocessor_configuration configuration;
    configuration.predefines.push_back({"VALUE", "ConfiguredValue"});
    string_table strings;
    string_id expected;
    tests.expect(succeeded(strings.intern("ConfiguredValue", expected)), "intern configured alias");
    semantic_input input{files, lexical, configuration, strings};
    for (int replay = 0; replay < 2; ++replay) {
        tests.expect(succeeded(input.start(root_id, semantic_input_mode::header)), "start once replay");
        std::size_t identifiers = 0;
        server_status status = server_status::success;
        while (!input.finished() && succeeded(status)) {
            semantic_token token;
            status = input.next(token);
            if (succeeded(status) && token.kind == token_kind::identifier) {
                ++identifiers;
                tests.expect(token.identifier == expected, "predefine applies inside angled include");
            }
        }
        tests.expect(succeeded(status) && identifiers == 1,
            "once deduplicates mixed include spellings and resets for next root replay");
    }

    const temporary_source inactive{"inactive_once",
        "#ifdef NEVER_DEFINED\n#pragma once\n#endif\nVALUE\n"};
    const auto inactive_name = inactive.path().filename().string();
    const temporary_source inactive_root{"inactive_once_root",
        "#include <" + inactive_name + ">\n#include <" + inactive_name + ">\n"};
    file_context inactive_files;
    lexical_generation inactive_lexical;
    file_id inactive_id;
    if (prepare_root(tests, inactive_root.path(), inactive_files, inactive_lexical, inactive_id)) {
        semantic_input inactive_input{inactive_files, inactive_lexical, configuration, strings};
        tests.expect(succeeded(inactive_input.start(inactive_id, semantic_input_mode::header)),
            "start inactive once replay");
        std::size_t identifiers = 0;
        server_status status = server_status::success;
        while (!inactive_input.finished() && succeeded(status)) {
            semantic_token token;
            status = inactive_input.next(token);
            identifiers += succeeded(status) && token.kind == token_kind::identifier ? 1 : 0;
        }
        tests.expect(succeeded(status) && identifiers == 2, "inactive pragma once does not suppress inclusion");
    }

    const temporary_source self{"self_once", ""};
    {
        std::ofstream stream{self.path(), std::ios::binary | std::ios::trunc};
        stream << "#pragma once\n#include <" << self.path().filename().string()
               << ">\nstruct SelfOnce {};\n";
    }
    parser_failure failure;
    tests.expect(succeeded(parse_file(tests, self.path(), failure)), "pragma once stops self inclusion");
    for (const auto text : {"#pragma once extra\n", "#pragma unknown\n", "#include <>\n"}) {
        const temporary_source invalid{"invalid_once_include", text};
        tests.expect(!succeeded(parse_file(tests, invalid.path(), failure)),
            "unsupported pragma and empty include fail closed");
    }
}

void test_self_include_guard(
    test_state& tests) {

    const auto nonce =
        std::chrono::steady_clock::now().
            time_since_epoch().count();

    const auto path =
        std::filesystem::temp_directory_path() /
        ("server_engine_v4_self_include_" +
         std::to_string(nonce) +
         ".hpp");

    const auto filename =
        path.filename().string();

    const std::string text =
        "#ifndef A_HPP\n"
        "#define A_HPP\n"
        "#include \"" +
        filename +
        "\"\n"
        "#endif\n";

    {
        std::ofstream stream{
            path,
            std::ios::binary |
                std::ios::trunc};

        if (!stream) {
            throw std::runtime_error{
                "Cannot create self-include regression source"};
        }

        stream.write(
            text.data(),
            static_cast<std::streamsize>(
                text.size()));

        if (!stream) {
            throw std::runtime_error{
                "Cannot write self-include regression source"};
        }
    }

    parser_failure failure;

    tests.expect(
        succeeded(
            parse_file(
                tests,
                path,
                failure)),
        "guarded self-include completes without unterminated conditional");

    std::error_code error;
    std::filesystem::remove(
        path,
        error);
}

void test_parser_scope_limit(
    test_state& tests) {

    {
        const auto text =
            nested_namespaces(
                parser_scope_depth_limit);

        const temporary_source source{
            "namespace_limit_ok",
            text};

        parser_failure failure;

        tests.expect(
            succeeded(
                parse_file(
                    tests,
                    source.path(),
                    failure)),
            "parser accepts configured maximum namespace depth");
    }

    {
        const auto text =
            nested_namespaces(
                parser_scope_depth_limit + 1);

        const temporary_source source{
            "namespace_limit_fail",
            text};

        parser_failure failure;

        const auto status =
            parse_file(
                tests,
                source.path(),
                failure);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid,
            "parser rejects namespace depth above limit");

        tests.expect(
            failure.kind ==
                parser_failure_kind::unsupported &&
            failure.detail ==
                "Namespace nesting exceeds the supported parser scope depth",
            "parser reports namespace depth reason");
    }
}

void test_header_source_semantic_split(
    test_state& tests) {

    const temporary_source source{
        "source_before_header",
        "A instance;\n"
        "int value = 7;\n"};

    const temporary_source header{
        "header_after_source",
        "struct A { int field; };\n"};

    file_context files;
    lexical_generation lexical;

    file_id source_id;
    file_id header_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)) &&
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            source_id.value() == 1 &&
            header_id.value() == 2,
            "Source may precede Header in Project order")) {

        return;
    }

    const std::array<file_id, 2> roots{
        source_id,
        header_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "Header semantic pass precedes Source regardless of file_id order")) {

        return;
    }

    const auto type_name =
        strings.find("A");

    const auto instance_name =
        strings.find("instance");

    const auto value_name =
        strings.find("value");

    const auto type_identity =
        identities.find(
            identities.root(),
            type_name,
            identity_kind::type);

    const auto instance_identity =
        identities.find(
            identities.root(),
            instance_name,
            identity_kind::object);

    const auto value_identity =
        identities.find(
            identities.root(),
            value_name,
            identity_kind::object);

    const auto instance =
        G.find_object(
            instance_identity);

    const auto value =
        G.find_object(
            value_identity);

    construction_value value_initial;

    const auto type_handle_value =
        G.find_type(
            type_identity);

    const auto source_dependencies =
        sources.root_dependencies(
            source_id);

    tests.expect(
        type_identity &&
        type_handle_value &&
        instance &&
        value &&
        G.construction(
            value,
            value_initial) &&
        value_initial.kind ==
            construction_kind::unsigned_integer &&
        value_initial.bits() == 7,
        "Source consumes completed Header types and retains object initialization");

    tests.expect(
        source_dependencies.size() == 1 &&
        source_dependencies[0] ==
            source_dependency_ref::type(
                type_identity),
        "Source semantic root records dependency on global Header type");
}

void test_sparse_semantic_replay_order(
    test_state& tests) {

    const temporary_source source{
        "sparse_replay_source_first",
        "A instance;\n"
        "instance.field = 7;\n"};

    const temporary_source header{
        "sparse_replay_header_second",
        "struct A { int field; };\n"};

    file_context files;
    lexical_generation lexical;

    file_id source_id;
    file_id header_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)) &&
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            source_id.value() <
                header_id.value(),
            "prepare sparse replay roots with Source file_id before Header")) {

        return;
    }

    const std::array<file_id, 2>
        roots{
            source_id,
            header_id,
        };

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{
        strings};
    graph_delta G;
    source_map_delta sources;
    parser_failure failure;
    std::vector<parser_warning> warnings;

    if (!tests.expect(
            succeeded(
                parse_semantic_roots(
                    files,
                    lexical,
                    roots,
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure,
                    &warnings)),
            "sparse replay executes Header domain before Source domain")) {

        return;
    }

    const auto type =
        G.find_type(
            identities.find(
                identities.root(),
                strings.find("A"),
                identity_kind::type));

    const auto object =
        G.find_object(
            identities.find(
                identities.root(),
                strings.find("instance"),
                identity_kind::object));

    const auto member =
        G.find_member(
            type,
            strings.find("field"));

    object_initialization_record
        initialization;

    const auto replay_roots =
        sources.root_entries();

    tests.expect(
        type &&
        object &&
        member &&
        G.initialization(
            {
                G.identity(object),
                endpoint_ref{member},
            },
            initialization) &&
        initialization.value.kind ==
            construction_kind::
                unsigned_integer &&
        initialization.value.bits() == 7,
        "sparse replay produces Graph delta with Source initialization");

    tests.expect(
        replay_roots.size() == 2 &&
        replay_roots[0].root ==
            header_id &&
        replay_roots[1].root ==
            source_id &&
        replay_roots[0].
            initializations.count == 0 &&
        replay_roots[1].
            initializations.count == 1 &&
        sources.
            initialization_target_entries().
                size() == 1 &&
        warnings.empty(),
        "BUILD provenance retains canonical Header then Source replay order");
}


void test_flat_source_cursor(test_state& tests) {
    const std::string text = "alpha;" + std::string(70000, ' ') +
        "alpha = \"" + std::string(400, 'x') + "\";";
    const temporary_source source{"flat_source_cursor", text};
    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, source.path(), files, lexical, root, file_kind::source)) return;
    string_table strings;
    string_id alpha;
    tests.expect(succeeded(strings.intern("alpha", alpha)), "intern Source name");
    preprocessor_configuration configuration;
    configuration.predefines.push_back({"alpha", "replacement"});
    semantic_input_telemetry telemetry;
    semantic_input source_input{files, lexical, configuration, strings, &telemetry};
    for (int replay = 0; replay != 2; ++replay) {
        frontend_input reference{lexical};
        tests.expect(succeeded(reference.start(root)), "start stack cursor reference");
        tests.expect(succeeded(source_input.start(root, semantic_input_mode::source)), "start flat Source cursor");
        while (!reference.finished()) {
            frontend_token expected;
            semantic_token actual;
            if (!tests.expect(succeeded(reference.next(expected)) && succeeded(source_input.next(actual)),
                "decode Source with extended delta and length")) return;
            tests.expect(actual.file == expected.file && actual.kind == expected.kind &&
                actual.source_offset == expected.source_offset && actual.source_length == expected.source_length,
                "flat Source matches stack cursor positions");
            if (actual.kind == token_kind::identifier)
                tests.expect(actual.identifier == alpha, "Source ignores Header predefines and preserves identifier");
            else tests.expect(!actual.identifier, "nonidentifier has no stale name");
        }
        semantic_token eof;
        tests.expect(succeeded(source_input.next(eof)) && source_input.finished() &&
            eof.kind == token_kind::invalid && !eof.file, "flat Source EOF and replay reset");
        tests.expect(!succeeded(source_input.next(eof)), "Source rejects read after EOF");
    }
    tests.expect(telemetry.source_identifier_count == 4 && telemetry.source_token_count == 12,
        "Source cursor counts successful tokens across replays");

    // Encoded descriptors use the same decoder without borrowing a native arena.
    const std::array<std::uint32_t, 3> words{
        lexical_token::make(token_kind::string_literal, lexical_token::extended_delta,
            lexical_token::extended_length).value(), 70000, 402};
    const auto encoded = lexical_word_view::from_encoded(std::as_bytes(std::span{words}));
    std::uint32_t position = 0, offset = 0;
    semantic_token token;
    tests.expect(succeeded(decode_frontend_token(encoded, root, position, offset, token)) &&
        position == 3 && token.source_offset == 70000 && token.source_length == 402,
        "Source decoder handles encoded extended fields");
    position = 0; offset = 0;
    tests.expect(!succeeded(decode_frontend_token(std::span{words}.first(2), root, position, offset, token)) &&
        position == 0 && offset == 0, "truncated extension leaves cursor position unchanged");
}

void test_source_preprocessor_rejected(
    test_state& tests) {

    const temporary_source source{
        "source_preprocessor_rejected",
        "#define X int\n"
        "X value;\n"};

    file_context files;
    lexical_generation lexical;
    file_id root;

    if (!prepare_root(
            tests,
            source.path(),
            files,
            lexical,
            root,
            file_kind::source)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    const auto status =
        parse_semantic_project(
            files,
            lexical,
            1,
            configuration,
            strings,
            identities,
            G,
            sources,
            &failure);

    tests.expect(
        status ==
            server_status::project_configuration_invalid &&
        failure.kind ==
            parser_failure_kind::preprocessing &&
        failure.detail ==
            "C++ preprocessing directives are not supported in Source inputs",
        "Source rejects C++ preprocessing");
}

void test_nested_constructor_defaults(test_state& tests) {
    for (const bool invalid : {false, true}) {
        const temporary_source source{"nested_constructor_defaults",
            invalid ? "struct Leaf { int value; }; struct A { Leaf p; A() { p.missing = 2; } };"
            : "struct Leaf { int value; }; struct Mid { Leaf leaf; }; "
              "struct A { Mid p; A() { p.leaf.value = 1; p.leaf.value = 42; } }; "
              "struct B { Mid p; B() { p.leaf.value = 9; } };"};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, source.path(), files, lexical, root)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, 1, configuration,
            strings, identities, G, sources, &failure);
        tests.expect(succeeded(status) != invalid, "nested constructor path validation");
        if (!invalid && succeeded(status)) {
            const auto entries = G.constructor_defaults.entries();
            tests.expect(entries.size() == 2 && entries[0].value.bits() == 42 &&
                entries[1].value.bits() == 9 && entries[0].owner != entries[1].owner &&
                entries[0].path == strings.find("p.leaf.value"),
                "nested defaults are type-local and the last assignment wins");
        }
    }
}

void test_header_v2_aggregate_member_defaults(test_state& tests) {
    const struct { const char* source; bool valid; } cases[] = {
        {"struct Params { float thld; bool inc_dec; }; "
         "template<class T, int N> struct Array { T values[N]; }; "
         "struct FB { Params p = { .thld = 1.000000E+10f, .inc_dec = false }; "
         "Array<int, 4> samples = {{ 1, {}, 3, 4 }}; "
         "FB() { samples.values[2] = 42; } };", true},
        {"struct Params { int x; }; struct FB { Params p = { .absent = 1 }; };", false},
        {"struct Params { int x; int y; }; struct FB { Params p = { .y = 1, .x = 2 }; };", false},
        {"struct Params { int x; }; struct FB { Params p = { .x = 1, .x = 2 }; };", false},
        {"struct FB { int a[1] = { 1, 2 }; };", false},
    };
    for (const auto& item : cases) {
        const temporary_source source{"aggregate_member_defaults", item.source};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, source.path(), files, lexical, root)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, 1, configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        if (!tests.expect(succeeded(status) == item.valid, "Header V2 aggregate syntax validation") ||
            !item.valid) continue;

        const auto entries = G.constructor_defaults.entries();
        const auto lookup = [&](const char* path) {
            for (const auto& entry : entries) {
                if (entry.path == strings.find(path)) return &entry.value;
            }
            return static_cast<const construction_value*>(nullptr);
        };
        const auto* threshold = lookup("p.thld");
        const auto* direction = lookup("p.inc_dec");
        const auto* first = lookup("samples.values[0]");
        const auto* third = lookup("samples.values[2]");
        const auto* last = lookup("samples.values[3]");
        tests.expect(entries.size() == 5 && threshold && direction && direction->bits() == 0 &&
            first && first->bits() == 1 && third && third->bits() == 42 && last && last->bits() == 4 &&
            !lookup("samples.values[1]"), "Aggregate values use canonical paths and constructor precedence");
    }
}

void test_header_v2_relative_aggregate_references(test_state& tests) {
    const struct { const char* referent; bool valid; } cases[] = {
        {"Hist2.values[1]", true},
        {"Hist2[-1]", true},
        {"Hist2[-2]", false},
        {"this->Hist2.values[1]", true},
        {"Hist2.missing", false},
        {"Hist2.values[2]", false},
        {"incompatible", false}
    };
    for (const auto& item : cases) {
        const temporary_source header{"relative_aggregate_header",
            std::string{"static int initial = 19; struct [[cw::index(-1, values)]] History { int values[2]; }; struct Block { int& INP; int& initial_value; }; "
            "struct FB { Block Config_2 = { .INP = "} + item.referent +
            ", .initial_value = initial }; History Hist2; int& output = Hist2.values[0]; int& spare = unconnected; float incompatible; }; struct Rack { FB slots[2]; };"};
        const temporary_source source{"relative_aggregate_source",
            "FB first; FB second; Rack rack; int external; second.Config_2.INP = external;"};
        file_context files;
        lexical_generation lexical;
        file_id header_id, source_id;
        if (!succeeded(files.resolve(header.path(), file_kind::header, header_id)) ||
            !succeeded(files.resolve(source.path(), file_kind::source, source_id))) {
            tests.expect(false, "resolve Header aggregate reference fixture");
            return;
        }
        const std::array<file_id, 2> roots{header_id, source_id};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        if (succeeded(status) != item.valid) std::cerr << failure.detail << '\n';
        if (!tests.expect(succeeded(status) == item.valid, "Header aggregate reference validation") ||
            !item.valid) continue;

        std::size_t self_links = 0;
        for (const auto& link : G.link_entries())
            if (link.source.object == link.target.object) ++self_links;
        tests.expect(G.link_count() == 12 && self_links == 7,
            "Header links bind each instance and each array element; explicit Source link overrides default");
    }
}

void test_constructor_relative_order_links(test_state& tests) {
    const temporary_source header{"constructor_order_header",
        "struct Parent { unsigned int SectionOrder = 2; unsigned int ProgramOrder = 3; };"
        "struct Block { unsigned int& SectionOrder = unconnected; unsigned int& ProgramOrder = unconnected;"
        " unsigned int ExecOrder = 0; }; struct Check : Block { int& INP = unconnected; };"
        "struct FB : Parent { int Hist1 = 0; Check Config_1 = { .INP = Hist1 };"
        " FB() { Config_1.SectionOrder = SectionOrder; Config_1.ProgramOrder = this->ProgramOrder;"
        " Config_1.ExecOrder = 1; } };"
    };
    const temporary_source source{"constructor_order_source", "FB A; FB B; A.SectionOrder = 9;"};
    file_context files;
    lexical_generation lexical;
    file_id header_id, source_id;
    if (!succeeded(files.resolve(header.path(), file_kind::header, header_id)) ||
        !succeeded(files.resolve(source.path(), file_kind::source, source_id))) {
        tests.expect(false, "resolve constructor order fixture");
        return;
    }
    const std::array<file_id, 2> roots{header_id, source_id};
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
        strings, identities, G, sources, &failure, nullptr, nullptr, true);
    if (!succeeded(status)) std::cerr << failure.detail << '\n';
    if (!tests.expect(succeeded(status), "Header constructor resolves nested inherited order fields"))
        return;
    tests.expect(G.link_count() == 6 && std::all_of(G.link_entries().begin(), G.link_entries().end(),
        [](const auto& link) { return link.source.object == link.target.object; }),
        "Each FB instance binds its child to its own enclosing order fields");
    tests.expect(G.constructor_defaults.entries().size() == 1,
        "ExecOrder is a per-instance scalar constructor default");
}

void test_header_v2_record_index_attribute(test_state& tests) {
    const struct { const char* header; const char* source; bool valid; } cases[] = {
        {"struct Item { bool Enable; }; template<typename T, int Lower, int Upper> "
         "struct [[cw::index(Lower, values)]] Array { T values[Upper - Lower + 1]; };",
         "Array<Item, 1, 32> vars; vars[1].Enable = true; vars.values[0].Enable = false;", true},
        {"struct [[cw::index(-2, Data)]] Buffer { int Data[3]; };", "Buffer vars; vars[-2] = 7; vars.Data[0] = 8;", true},
        {"struct [[cw::index(1, Data)]] Buffer { int Data[3]; };", "Buffer vars; vars[0] = 7;", false},
        {"struct [[cw::index(Data)]] Buffer { int Data[3]; };", "Buffer vars; vars[2] = 7;", true},
        {"struct [[cw::index(Data)]] Buffer { int Data[3]; };", "Buffer vars; vars[3] = 7;", false},
        {"struct [[cw::index(Data)]] Buffer { int Data; };", "", false},
        {"struct [[cw::index(Missing)]] Buffer { int Data[3]; };", "", false},
        {"struct Prefix { int unrelated; }; struct [[cw::index(values)]] Storage { int values[4]; }; "
         "struct Buffer : Prefix, Storage {};", "Buffer vars; vars[0] = 7;", true},
        {"struct [[cw::index(values)]] A { int values[4]; }; "
         "struct [[cw::index(data)]] B { int data[4]; }; struct Buffer : A, B {};",
         "Buffer vars; vars[0] = 7;", false},
        {"struct [[cw::index(-1, values)]] Base { int values[4]; }; "
         "struct [[cw::index(2, data)]] Buffer : Base { int data[4]; };",
         "Buffer vars; vars[2] = 7;", true},
    };
    for (const auto& item : cases) {
        const temporary_source header{"index_attribute_header", item.header};
        const temporary_source source{"index_attribute_source", item.source};
        file_context files;
        lexical_generation lexical;
        file_id header_id, source_id;
        if (!succeeded(files.resolve(header.path(), file_kind::header, header_id)) ||
            !succeeded(files.resolve(source.path(), file_kind::source, source_id))) {
            tests.expect(false, "resolve indexed record fixture");
            return;
        }
        const std::array<file_id, 2> roots{header_id, source_id};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        if (succeeded(status) != item.valid) std::cerr << failure.detail << '\n';
        if (tests.expect(succeeded(status) == item.valid, "Header cw::index syntax and bounds") && item.valid) {
            tests.expect(G.initialization_count() == 1,
                "Indexed record uses the canonical backing member path");
        }
    }
}

void test_inherited_constructor_defaults(test_state& tests) {
    const struct { const char* text; bool valid; } cases[] = {
        {"enum Kind { NONE, BOOL }; struct A { unsigned char type = 0; }; struct B : A { B(){ type=NONE; type=BOOL; } };", true},
        {"struct A { int type=2; }; struct B : A {}; struct C : B { C(){type=7;} };", true},
        {"struct A { int type=2; }; struct B : A { B(){type=7;} int type; };", true},
        {"struct A { protected: int type; }; struct B : A { B(){type=7;} };", true},
        {"struct A { private: int type; }; struct B : A { B(){type=7;} };", false},
        {"struct A { int type; }; struct B : A {}; struct C : A {}; struct D : B,C { D(){type=7;} };", false},
        {"struct A { int type; }; struct B { int type; }; struct C : A,B { C(){type=7;} };", false},
        {"struct A { int type; }; struct B : A { B():type(7){} };", false},
        {"struct A { int type; }; struct B : A { B():type(7){type=8;} };", false},
        {"struct A { int type; }; struct B : A { B(){missing=7;} };", false},
        {"struct A { int type; }; struct B : A { B(){type=\"bad\";} };", false},
        {"struct A { float x; A():x(0.f){} };", true},
        {"struct A { double x=0.1f; float y=1.e2F; double z=-0.f; };", true},
        {"struct A { float x=1.e100f; };", false},
        {"struct A { float x=1.0ff; };", false},
        {"struct A { float x=1f; };", false},
        {"struct A { A& operator++(); A& operator++(int); A& operator--(); A& operator--(int); };", true},
        {"struct A { A& operator++(double); };", false},
        {"struct A { A& operator++(int,int); };", false},
        {"struct A { A& operator++(int unused); };", true},
        {"struct A { int x; A():x(7){} A(const int*); A(int, double); };", true},
        {"struct A { A(const A&); A(A&&) noexcept = default; A(int) = delete; A(void){} };", true},
        {"struct A { int x; A(int v):x(v){ x=99; if(v){x=100;} } A():x(7){} };", true},
        {"struct A { A(int (*f)(int), int values[2]); A(double v=1.0) noexcept(true); };", true},
        {"struct A { A(int,); };", false},
        {"struct A { A(,int); };", false},
        {"struct A { A(int; };", false},
        {"struct A { A(int v):x(v]{} };", false},
        {"struct A { A(int v){ if(v){ } };", false},
        {"struct A { A(){} A(void){} };", false},
        {"struct A { A(int) = 0; };", false},
        {"struct A { A(void* p); };", true},
        {"struct A { A(void,int); };", false},
        {"struct A { int x=7; int f(){x=99; if(x){return x;} return 0;} int y=8; };", true},
        {"struct A { int* values; int& operator[](int i){return values[i];} };", true},
        {"struct A { virtual ~A(){} virtual int f(){return 1;} operator bool() const {return true;} };", true},
        {"struct A { int f(){ const char* text=\"}])\"; /* } */ return 1; } };", true},
        {"struct A { int f(){return (1];} };", false},
        {"struct A { int f(){return 1; };", false},
        {"struct A { virtual int f()=0 {} };", false},
        {"struct A { int f()=delete {} };", false},
    };
    for (const auto& item : cases) {
        const temporary_source source{"inherited_constructor_defaults", item.text};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, source.path(), files, lexical, root)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        configuration.root_directory = source.path().parent_path();
        const std::array<file_id, 1> roots{root};
        prepared_include_closure_v2 closure;
        prepared_include_failure_v2 preparation_failure;
        if (!tests.expect(succeeded(prepare_header_include_closure_v2(
            files, roots, configuration, closure, &preparation_failure)),
            "prepare inherited constructor fixture")) return;
        preprocessor_v2_failure preprocessing_failure;
        semantic_preprocessor_v2 input{files, closure.view(), configuration, strings, &preprocessing_failure};
        if (!tests.expect(succeeded(input.start(root)), "start inherited constructor fixture")) return;
        parser_v2_failure failure;
        header_parser_v2 parser{input, identities, G, &failure};
        if (!tests.expect(succeeded(sources.reset(files.size())) && succeeded(sources.begin_root(root)),
            "start inherited constructor provenance")) return;
        parser.set_provenance(&sources);
        const auto status = parser.parse();
        tests.expect(succeeded(status) == item.valid, item.text);
        if (succeeded(status) != item.valid) std::cerr << failure.detail << '\n';
        if (succeeded(status) && std::string_view{item.text}.starts_with("struct A { int x=7; int f()")) {
            const auto handle = G.find_type(identities.find(identities.root(), strings.find("A"), identity_kind::type));
            const auto* x = G.construction(handle, G.find_member(handle, strings.find("x")));
            const auto* y = G.construction(handle, G.find_member(handle, strings.find("y")));
            tests.expect(G.member_count() == 2 && x && y && x->bits() == 7 && y->bits() == 8 &&
                G.constructor_defaults.entries().empty(), "opaque method body leaves field layout and defaults unchanged");
        }
        if (succeeded(status) && std::string_view{item.text}.starts_with("struct A { int x; A(int v)")) {
            const auto handle = G.find_type(identities.find(identities.root(), strings.find("A"), identity_kind::type));
            const auto* x = G.construction(handle, G.find_member(handle, strings.find("x")));
            tests.expect(x && x->bits() == 7 && G.constructor_defaults.entries().empty(),
                "parameterized constructor body supplies no automatic object defaults");
        }
        if (succeeded(status) && std::string_view{item.text}.starts_with("struct A { double x=0.1f")) {
            const auto handle = G.find_type(identities.find(identities.root(), strings.find("A"), identity_kind::type));
            const auto* x = G.construction(handle, G.find_member(handle, strings.find("x")));
            const auto* z = G.construction(handle, G.find_member(handle, strings.find("z")));
            tests.expect(x && x->kind == construction_kind::real &&
                std::bit_cast<double>(x->bits()) == static_cast<double>(0.1f),
                "float suffix rounds to float before canonical double promotion");
            tests.expect(z && z->bits() == (std::uint64_t{1} << 63),
                "float suffix preserves negative zero");
        }
        if (item.valid && std::string_view{item.text}.starts_with("enum Kind")) {
            const auto entries = G.constructor_defaults.entries();
            tests.expect(entries.size() == 1 && entries[0].value.bits() == 1 &&
                entries[0].path == strings.find("type"),
                "inherited enum constant assignment retains the final value");
        }
    }
}

void test_constructor_aggregate_defaults(test_state& tests) {
    for (const auto init : {"{.name = \"hello\", .value = 42, .scale = 1.5}",
        "{\"hello\", 42, 1.5}", "{.value = 42, .name = \"hello\"}", "{\"hello\", .value = 42}"}) {
        const bool valid = std::string_view{init} == "{.name = \"hello\", .value = 42, .scale = 1.5}" ||
            std::string_view{init} == "{\"hello\", 42, 1.5}";
        const temporary_source source{"aggregate_constructor", std::string{
            "struct A { char name[8]; int value; double scale; }; struct B { A a; B() : a"} + init + " {} };"};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, source.path(), files, lexical, root)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, 1, configuration,
            strings, identities, G, sources, &failure);
        tests.expect(succeeded(status) == valid, "C++ aggregate constructor designated and positional forms");
        if (valid && succeeded(status)) {
            const auto entries = G.constructor_defaults.entries();
            tests.expect(entries.size() == 10, "aggregate constructor stores every char and scalar value");
            for (const auto& entry : entries) {
                const auto path = strings.get(entry.path);
                if (path == "a.value") tests.expect(entry.value.bits() == 42, "aggregate integer value");
                if (path == "a.scale") tests.expect(std::bit_cast<double>(entry.value.bits()) == 1.5, "aggregate real value");
                if (path == "a.name[0]") tests.expect(entry.value.bits() == 'h', "aggregate string value");
                if (path == "a.name[5]") tests.expect(entry.value.bits() == 0, "aggregate string terminator");
            }
        }
    }
}

void test_constructor_array_defaults(test_state& tests) {
    for (const auto target : {"a[0][1]", "items[1].value", "a[2][0]", "a[0][3]",
        "a[-1][0]", "a[18446744073709551616][0]", "a[1+0][0]", "items[0].value[0]"}) {
        const auto valid = std::string_view{target} == "a[0][1]" || std::string_view{target} == "items[1].value";
        const std::string text = std::string{"struct Leaf { int value; }; struct A { int a[2][3]; Leaf items[2]; A() { "} +
            target + " = 1; " + target + " = 42; } };";
        const temporary_source source{"constructor_array_defaults", text};
        file_context files;
        lexical_generation lexical;
        file_id root;
        if (!prepare_root(tests, source.path(), files, lexical, root)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, 1, configuration,
            strings, identities, G, sources, &failure);
        tests.expect(succeeded(status) == valid, "constructor array indices validate shape and bounds");
        if (valid && succeeded(status)) {
            const auto entries = G.constructor_defaults.entries();
            tests.expect(entries.size() == 1 && entries[0].path == strings.find(target) &&
                entries[0].value.bits() == 42, "constructor array assignments retain the last value");
        }
    }
}

void test_class_abi_semantics(
    test_state& tests) {

    const temporary_source source{
        "class_abi_semantics",
        "struct A {\n"
        "    virtual void f();\n"
        "    int a;\n"
        "};\n"
        "struct B : public A {\n"
        "    void f() override;\n"
        "    int b;\n"
        "};\n"
        "struct C : A {\n"
        "    virtual ~C();\n"
        "    int c;\n"
        "};\n"
        "struct Plain {\n"
        "    int value;\n"
        "};\n"};

    file_context files;
    lexical_generation lexical;
    file_id root;

    if (!prepare_root(
            tests,
            source.path(),
            files,
            lexical,
            root)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    1,
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse class ABI semantic declarations")) {

        return;
    }

    const auto type =
        [&](std::string_view name) {
            return G.find_type(
                identities.find(
                    identities.root(),
                    strings.find(name),
                    identity_kind::type));
        };

    const auto a = type("A");
    const auto b = type("B");
    const auto c = type("C");
    const auto plain = type("Plain");

    const auto* a_entry = G.find(a);
    const auto* b_entry = G.find(b);
    const auto* c_entry = G.find(c);
    const auto* plain_entry = G.find(plain);

    const auto b_bases =
        G.bases(b);

    const auto c_bases =
        G.bases(c);

    tests.expect(
        a_entry != nullptr &&
        b_entry != nullptr &&
        c_entry != nullptr &&
        plain_entry != nullptr &&
        a_entry->polymorphic() &&
        b_entry->polymorphic() &&
        c_entry->polymorphic() &&
        !plain_entry->polymorphic() &&
        G.polymorphic(a) &&
        G.polymorphic(b) &&
        G.polymorphic(c) &&
        !G.polymorphic(plain),
        "virtual declarations and inheritance normalize to type polymorphic flag");

    tests.expect(
        b_bases.size() == 1 &&
        b_bases[0].type == G.identity(a) &&
        b_bases[0].access ==
            graph_member_access::
                public_access &&
        !b_bases[0].virtual_base() &&
        c_bases.size() == 1 &&
        c_bases[0].type == G.identity(a),
        "single non-virtual base relation retained directly by type_entry");

    const temporary_source virtual_base{
        "class_abi_virtual_base",
        "struct A {};\n"
        "struct B : virtual A {};\n"};

    parser_failure virtual_failure;

    tests.expect(
        parse_file(
            tests,
            virtual_base.path(),
            virtual_failure) ==
                server_status::
                    project_configuration_invalid &&
        virtual_failure.kind ==
            parser_failure_kind::unsupported &&
        virtual_failure.detail ==
            "Virtual base classes are not implemented in CXX-CLASS-ABI-V1",
        "virtual inheritance fails closed before Runtime ABI layout");

    const temporary_source multiple_base{
        "class_abi_multiple_base",
        "struct A {};\n"
        "struct B {};\n"
        "struct C : A, B {};\n"};

    parser_failure multiple_failure;

    tests.expect(
        succeeded(parse_file(
            tests,
            multiple_base.path(),
            multiple_failure)),
        "multiple nonvirtual inheritance is accepted by the Header semantic slice");
}

void test_record_scratch_isolation(test_state& tests) {
    const temporary_source source{
        "record_scratch_isolation",
        "struct A { int x = 7; int y = 9; A() : x(11) {} };\n"
        "struct B { int x; };\n"
        "struct Empty {};\n"
        "struct Forward;\n"
        "struct C { int x = 3; int y; int z = 5; };\n"
        "struct D { int x; D() : x(13) {} };\n"};

    file_context files;
    lexical_generation lexical;
    file_id root;
    if (!prepare_root(tests, source.path(), files, lexical, root)) {
        return;
    }
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    if (!tests.expect(succeeded(parse_semantic_project(
            files, lexical, 1, configuration, strings, identities, G, sources,
            &failure)), "parse records with growing/shrinking scratch storage")) {
        return;
    }
    const auto check = [&](std::string_view name, std::size_t count,
                           std::string_view member, std::uint64_t value) {
        const auto type = G.find_type(identities.find(
            identities.root(), strings.find(name), identity_kind::type));
        const auto* initial = G.construction(type, G.find_member(type, strings.find(member)));
        (void)tests.expect(type && G.members(type).size() == count && initial != nullptr &&
                     initial->kind == (value == 0 ? construction_kind::zero :
                                                  construction_kind::unsigned_integer) &&
                     initial->bits() == value,
                     "record members and initialization do not leak between definitions");
    };
    check("A", 2, "x", 11);
    check("A", 2, "y", 9);
    check("B", 1, "x", 0);
    check("C", 3, "x", 3);
    check("C", 3, "y", 0);
    check("C", 3, "z", 5);
    check("D", 1, "x", 13);

    const auto forward_identity =
        identities.find(
            identities.root(),
            strings.find("Forward"),
            identity_kind::type);

    tests.expect(
        forward_identity &&
        !G.find_type(forward_identity),
        "declaration-only Header WHO has no Graph WHERE");
}

void test_header_streaming_order(
    test_state& tests) {

    // Valid: B is defined before A uses B by value.
    {
        const temporary_source first{
            "header_stream_b",
            "struct B { int X; };\n"};

        const temporary_source second{
            "header_stream_a",
            "struct A { B Value; };\n"};

        file_context files;
        lexical_generation lexical;
        file_id first_id;
        file_id second_id;

        if (!tests.expect(
                succeeded(
                    files.resolve(
                        first.path(),
                        file_kind::header,
                        first_id)) &&
                succeeded(
                    files.resolve(
                        second.path(),
                        file_kind::header,
                        second_id)),
                "resolve ordered Header streaming roots")) {

            return;
        }

        const std::array<file_id, 2> roots{
            first_id,
            second_id};

        if (!prepare_all_roots(
                tests,
                files,
                lexical,
                roots)) {

            return;
        }

        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;

        if (!tests.expect(
                succeeded(
                    parse_semantic_project(
                        files,
                        lexical,
                        roots.size(),
                        configuration,
                        strings,
                        identities,
                        G,
                        sources,
                        &failure)),
                "Header streaming follows declaration order")) {

            return;
        }

        const auto a_identity =
            identities.find(
                identities.root(),
                strings.find("A"),
                identity_kind::type);

        const auto b_identity =
            identities.find(
                identities.root(),
                strings.find("B"),
                identity_kind::type);

        const auto a_type =
            G.find_type(
                a_identity);

        const auto b_type =
            G.find_type(
                b_identity);

        const auto value =
            G.find_member(
                a_type,
                strings.find("Value"));

        const auto* member =
            G.member(
                a_type,
                value);

        type_handle resolved;

        tests.expect(
            a_identity &&
            b_identity &&
            a_type &&
            b_type &&
            member != nullptr &&
            G.named(
                member->type,
                resolved) &&
            resolved ==
                b_type,
            "Header streaming preserves named member type");
    }

    // Invalid: a later declaration must not make an earlier by-value use valid.
    {
        const temporary_source source{
            "header_stream_reverse",
            "struct A { B Value; };\n"
            "struct B { int X; };\n"};

        parser_failure failure;

        const auto status =
            parse_file(
                tests,
                source.path(),
                failure);

        tests.expect(
            status ==
                server_status::
                    project_configuration_invalid,
            "Header streaming rejects by-value use before declaration");

        tests.expect(
            failure.kind ==
                parser_failure_kind::semantic &&
            failure.detail ==
                "Named type is not declared in the visible semantic scope",
            "Header streaming reports undeclared earlier type");
    }

    // Valid: a prior declaration establishes WHO for pointer use without
    // allocating WHERE. A is defined before B, so WHERE(A) must precede
    // WHERE(B) after B is finally defined.
    {
        const temporary_source source{
            "header_stream_forward_pointer",
            "struct B;\n"
            "struct A { B* Value; };\n"
            "struct B { int X; };\n"};

        file_context files;
        lexical_generation lexical;
        file_id root;

        if (!prepare_root(
                tests,
                source.path(),
                files,
                lexical,
                root)) {

            return;
        }

        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;

        if (!tests.expect(
                succeeded(
                    parse_semantic_project(
                        files,
                        lexical,
                        1,
                        configuration,
                        strings,
                        identities,
                        G,
                        sources,
                        &failure)),
                "Header streaming accepts prior WHO for pointer type")) {

            return;
        }

        const auto a_identity =
            identities.find(
                identities.root(),
                strings.find("A"),
                identity_kind::type);

        const auto b_identity =
            identities.find(
                identities.root(),
                strings.find("B"),
                identity_kind::type);

        const auto a_type =
            G.find_type(
                a_identity);

        const auto b_type =
            G.find_type(
                b_identity);

        const auto value =
            G.find_member(
                a_type,
                strings.find("Value"));

        const auto* member =
            G.member(
                a_type,
                value);

        derived_type_record pointer;
        type_handle resolved;

        tests.expect(
            a_identity &&
            b_identity &&
            a_type &&
            b_type &&
            a_type.value() <
                b_type.value(),
            "Forward declaration does not allocate Graph WHERE");

        tests.expect(
            member != nullptr &&
            G.derived(
                member->type,
                pointer) &&
            pointer.kind ==
                derived_type_kind::pointer &&
            G.named(
                pointer.child,
                resolved) &&
            resolved ==
                b_type,
            "Forward pointer retains named WHO through later materialization");
    }

    // A forward WHO is not a complete by-value object type.
    {
        const temporary_source source{
            "header_stream_forward_by_value",
            "struct B;\n"
            "struct A { B Value; };\n"
            "struct B { int X; };\n"};

        parser_failure failure;

        tests.expect(
            parse_file(
                tests,
                source.path(),
                failure) ==
                server_status::
                    project_configuration_invalid,
            "Forward declaration is incomplete for by-value member storage");
    }
}


void test_header_static_constructor_binding(
    test_state& tests) {

    const temporary_source first{
        "header_static_a",
        "static int a = 5;\n"
        "struct A {\n"
        "    int& b;\n"
        "    A() : b(a) {}\n"
        "};\n"};

    const temporary_source second{
        "header_static_b",
        "static int a = 7;\n"
        "struct B {\n"
        "    int& b;\n"
        "    B() : b(a) {}\n"
        "};\n"};

    file_context files;
    lexical_generation lexical;

    file_id first_id;
    file_id second_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    first.path(),
                    file_kind::header,
                    first_id)) &&
            succeeded(
                files.resolve(
                    second.path(),
                    file_kind::header,
                    second_id)),
            "resolve Header static roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        first_id,
        second_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse Header static constructor bindings")) {

        return;
    }

    tests.expect(
        G.object_count() == 2,
        "internal static object is distinct per semantic root");

    const auto first_static =
        G.object_at(0);

    const auto second_static =
        G.object_at(1);

    const auto* first_object =
        G.find(first_static);

    const auto* second_object =
        G.find(second_static);

    construction_value first_initial;
    construction_value second_initial;

    tests.expect(
        first_object != nullptr &&
        second_object != nullptr &&
        first_object->internal_static() &&
        second_object->internal_static() &&
        G.construction(
            first_static,
            first_initial) &&
        G.construction(
            second_static,
            second_initial) &&
        first_initial.kind ==
            construction_kind::unsigned_integer &&
        second_initial.kind ==
            construction_kind::unsigned_integer &&
        first_initial.bits() == 5 &&
        second_initial.bits() == 7,
        "Header static storage and initialization retained in G");

    const auto a_name =
        strings.find("A");

    const auto b_name =
        strings.find("B");

    const auto member_name =
        strings.find("b");

    const auto a_type =
        G.find_type(
            identities.find(
                identities.root(),
                a_name,
                identity_kind::type));

    const auto b_type =
        G.find_type(
            identities.find(
                identities.root(),
                b_name,
                identity_kind::type));

    const auto a_member =
        G.find_member(
            a_type,
            member_name);

    const auto b_member =
        G.find_member(
            b_type,
            member_name);

    const auto* a_initial =
        G.construction(
            a_type,
            a_member);

    const auto* b_initial =
        G.construction(
            b_type,
            b_member);

    tests.expect(
        a_initial != nullptr &&
        b_initial != nullptr &&
        a_initial->kind ==
            construction_kind::object_binding &&
        b_initial->kind ==
            construction_kind::object_binding &&
        a_initial->operand ==
            G.identity(
                first_static).value() &&
        b_initial->operand ==
            G.identity(
                second_static).value(),
        "constructor reference binds to root-local Header static object");

    const auto static_name =
        strings.find("a");

    tests.expect(
        !identities.find(
            identities.root(),
            static_name,
            identity_kind::object),
        "Header internal static is not visible as a Source Project object");
}


void test_source_bit_initialization(test_state& tests) {
    const temporary_source header{"bit_header",
        "using U_BOOL = bool; using U_INT [[cw::bits(U_BOOL, 16)]] = int16_t; "
        "using Narrow [[cw::bits(U_BOOL, 1 + 1)]] = int16_t; using Plain = int16_t;"};
    const std::pair<std::string_view, bool> cases[] = {
        {"U_INT DataBuf[16]; DataBuf[1].0 = true; DataBuf[1].1 = false; DataBuf[1].15 = true;", true},
        {"Narrow x; x.2 = true;", false},
        {"Plain x; x.0 = true;", false},
        {"U_INT x; x.16 = true;", false},
    };
    for (const auto& [code, valid] : cases) {
        const temporary_source source{"bit_source", std::string{code}};
        file_context files;
        lexical_generation lexical;
        file_id h, s;
        (void)files.resolve(header.path(), file_kind::header, h);
        (void)files.resolve(source.path(), file_kind::source, s);
        const std::array roots{h, s};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        preprocessor_configuration configuration;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        if (!tests.expect(succeeded(status) == valid, "Source V2 resolves bit ranges per using alias")) {
            std::cerr << failure.detail << '\n';
            continue;
        }
        if (!valid) continue;
        const auto bool_alias = identities.find(identities.root(), strings.find("U_BOOL"), identity_kind::type);
        tests.expect(G.initialization_count() == 3, "Source preserves three distinct bit endpoints");
        for (const auto& entry : G.initialization_entries()) {
            const auto path = G.endpoint_path_steps(entry.target.member.path());
            endpoint_path_record path_record;
            tests.expect(G.endpoint_path(entry.target.member.path(), path_record) &&
                path.size() == 2 && path.back().kind == endpoint_path_step_kind::bit_index &&
                path_record.value_type == G.named(bool_alias),
                "Bit endpoint is typed as the nominated bool alias");
        }
    }
}

void test_source_string_assignment(test_state& tests) {
    for (const bool frontend_v2 : {false, true}) {
    for (const auto literal : {"\"0.0.3\"", "\"\"", "\"A\\n\\x42\\103\"", "\"ab\" \"cd\"",
        "\"12345678\"", "\"\\x100\"", "L\"wide\""}) {
        const bool valid = std::string_view{literal} != "\"12345678\"" &&
            std::string_view{literal} != "\"\\x100\"" && std::string_view{literal} != "L\"wide\"";
        const temporary_source header{"string_header", "typedef unsigned char byte; typedef byte octet; struct Base { char VAL[8]; }; struct Text : Base {}; struct T { Text text; int& ref; byte code; };"};
        const temporary_source source{"string_source", std::string{"octet flag; int value; T a; a.ref = value; a.text.VAL = \"longer\"; a.text.VAL = "} + literal + ";"};
        file_context files;
        lexical_generation lexical;
        file_id h, s;
        (void)files.resolve(header.path(), file_kind::header, h);
        (void)files.resolve(source.path(), file_kind::source, s);
        const std::array<file_id, 2> roots{h, s};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        preprocessor_configuration configuration;
        parser_failure failure;
        std::vector<parser_warning> warnings;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, &warnings, nullptr, frontend_v2);
        tests.expect(succeeded(status) == valid, "Source string bounds, escapes and literal encoding");
        if (valid && succeeded(status)) {
            tests.expect(warnings.size() == 1 &&
                warnings.front().kind == parser_warning_kind::duplicate_initialization,
                "repeated string emits one warning for the whole statement");
            const auto entries = G.initialization_entries();
            const std::string expected = std::string_view{literal} == "\"0.0.3\"" ? "0.0.3" :
                std::string_view{literal} == "\"\"" ? "" : std::string_view{literal} == "\"ab\" \"cd\"" ? "abcd" : "A\nBC";
            tests.expect(entries.size() == 1 && G.link_entries().size() == 1, "inherited string and whole-object binding normalize");
            for (const auto& entry : entries) {
                tests.expect(entry.value.kind == construction_kind::byte_array && entry.value.high == 0 &&
                    entry.value.operand == 8 && strings.spelling(entry.value.low) == expected,
                    "Source string stores one literal and an implicit zero tail");
            }
        }
    }
    }
}

void test_packed_source_char_overwrites(test_state& tests) {
    for (const bool frontend_v2 : {false, true}) {
        const temporary_source header{"packed_char_header", "struct T { char text[19]; char partial[9]; };"};
        const temporary_source source{"packed_char_source",
            "T a; a.text[7]=33; a.text=\"abcdefghijklmnopq\"; a.text[8]=35; "
            "a.text=\"xy\"; a.text[18]=90; a.partial[7]=65; a.partial[8]=66;"};
        file_context files; lexical_generation lexical; file_id h, f;
        (void)files.resolve(header.path(), file_kind::header, h);
        (void)files.resolve(source.path(), file_kind::source, f);
        const std::array roots{h, f};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        string_table strings; identity_space identities{strings}; graph G; source_map sources;
        preprocessor_configuration configuration; parser_failure failure;
        if (!tests.expect(succeeded(parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, frontend_v2)),
            "parse packed char scalar/string overwrites in both parsers")) return;
        tests.expect(G.initialization_count() == 2, "19-byte string and sparse 9-byte array occupy two whole-array records");
        for (const auto& entry : G.initialization_entries()) {
            const auto member = entry.target.member.direct_member().value();
            const auto data = strings.spelling(entry.value.low);
            const auto mask = strings.spelling(entry.value.high);
            const auto extent = member == 0 ? 19u : 9u;
            tests.expect(entry.value.kind == construction_kind::byte_array && entry.value.operand == extent,
                "canonical char writes use one whole-array value");
            for (unsigned index = 0; index < extent; ++index) {
                const bool written = entry.value.high == 0 || (index / 8 < mask.size() &&
                    (static_cast<unsigned char>(mask[index / 8]) & (1u << (index % 8))));
                if (member == 0) {
                    const unsigned expected = index == 0 ? 'x' : index == 1 ? 'y' : index == 18 ? 'Z' : 0;
                    tests.expect(written && (index < data.size() ? static_cast<unsigned char>(data[index]) : 0) == expected,
                        "whole string overwrite clears earlier scalar and long-string tail");
                } else tests.expect(written == (index == 7 || index == 8),
                    "sparse char assignments preserve untouched constructor bytes");
            }
        }
    }
}

void test_source_string_scratch_lifetime(test_state& tests) {
    for (const bool frontend_v2 : {false, true}) {
        const temporary_source header{"scratch_header",
            "struct Inner { char large[128]; }; struct T { char small[8]; Inner nested; };"};
        const temporary_source source{"scratch_source",
            "T a; a.nested.large = \"abcdefghijklmnopqrstuvwxyz0123456789\"; "
            "a.small = \"B\"; a.nested.large = \"\"; a.small = \"C\" \"D\";"};
        file_context files;
        lexical_generation lexical;
        file_id h, s;
        (void)files.resolve(header.path(), file_kind::header, h);
        (void)files.resolve(source.path(), file_kind::source, s);
        const std::array<file_id, 2> roots{h, s};
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        preprocessor_configuration configuration;
        parser_failure failure;
        std::vector<parser_warning> warnings;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, &warnings, nullptr, frontend_v2);
        if (!tests.expect(succeeded(status), "alternating Source string lengths and path depths")) return;
        tests.expect(warnings.size() == 2, "scratch reuse preserves overwrite warning count");
        tests.expect(G.initialization_entries().size() == 2, "scratch outputs own all final string values");
        for (const auto& entry : G.initialization_entries()) {
            tests.expect(entry.value.kind == construction_kind::byte_array && entry.value.high == 0 &&
                strings.spelling(entry.value.low) == (entry.value.operand == 8 ? "CD" : ""),
                "scratch reuse leaves no stale literal bytes or path components");
        }
    }
}

void test_source_value_initialization(
    test_state& tests) {

    const temporary_source header{
        "source_value_initialization_header",
        "struct T { int param; int& in; int out; };\n"};

    const temporary_source source{
        "source_value_initialization_source",
        "T a;\n"
        "T b;\n"
        "a.param = 5;\n"
        "a.in = b.out;\n"};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve Source value initialization roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    preprocessor_configuration configuration;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse Source scalar initialization and reference link")) {

        return;
    }

    const auto a =
        G.find_object(
            identities.find(
                identities.root(),
                strings.find("a"),
                identity_kind::object));

    const auto type =
        G.find_type(
            identities.find(
                identities.root(),
                strings.find("T"),
                identity_kind::type));

    const auto param =
        G.find_member(
            type,
            strings.find("param"));

    const auto initializations =
        G.initialization_entries();

    tests.expect(
        a &&
        param &&
        initializations.size() == 1 &&
        initializations[0].target.object ==
            G.identity(a) &&
        initializations[0].target.member ==
            endpoint_ref{param} &&
        initializations[0].value.kind ==
            construction_kind::unsigned_integer &&
        initializations[0].value.bits() == 5 &&
        G.link_count() == 1,
        "Source keeps scalar initialization separate from reference link");

    const temporary_source invalid_source{
        "source_value_copy_rejected",
        "T a;\n"
        "T b;\n"
        "a.param = b.out;\n"};

    file_context invalid_files;
    lexical_generation invalid_lexical;

    file_id invalid_header_id;
    file_id invalid_source_id;

    if (!tests.expect(
            succeeded(
                invalid_files.resolve(
                    header.path(),
                    file_kind::header,
                    invalid_header_id)) &&
            succeeded(
                invalid_files.resolve(
                    invalid_source.path(),
                    file_kind::source,
                    invalid_source_id)),
            "resolve invalid Source value-copy roots")) {

        return;
    }

    const std::array<file_id, 2> invalid_roots{
        invalid_header_id,
        invalid_source_id};

    if (!prepare_all_roots(
            tests,
            invalid_files,
            invalid_lexical,
            invalid_roots)) {

        return;
    }

    string_table invalid_strings;
    identity_space invalid_identities{
        invalid_strings};
    graph invalid_G;
    source_map invalid_sources;
    preprocessor_configuration
        invalid_configuration;
    parser_failure invalid_failure;

    const auto invalid_status =
        parse_semantic_project(
            invalid_files,
            invalid_lexical,
            invalid_roots.size(),
            invalid_configuration,
            invalid_strings,
            invalid_identities,
            invalid_G,
            invalid_sources,
            &invalid_failure);

    tests.expect(
        invalid_status ==
            server_status::
                project_configuration_invalid &&
        invalid_failure.kind ==
            parser_failure_kind::unsupported &&
        invalid_G.initialization_count() == 0,
        "Source rejects value-to-value assignment");
}


void test_source_value_initialization_last_wins(
    test_state& tests) {

    const temporary_source header{
        "source_value_last_wins_header",
        "struct T { int param = 1; };\n"};

    const std::string first_text{
        "T a;\n"
        "a.param = 5;\n"};

    const std::string second_text{
        "a.param = 7;\n"};

    const temporary_source first{
        "source_value_last_wins_first",
        first_text};

    const temporary_source second{
        "source_value_last_wins_second",
        second_text};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id first_id;
    file_id second_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    first.path(),
                    file_kind::source,
                    first_id)) &&
            succeeded(
                files.resolve(
                    second.path(),
                    file_kind::source,
                    second_id)),
            "resolve Source last-wins initialization roots")) {

        return;
    }

    const std::array<file_id, 3> roots{
        header_id,
        first_id,
        second_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    preprocessor_configuration configuration;
    parser_failure failure;
    std::vector<parser_warning> warnings;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure,
                    &warnings)),
            "parse Source last-wins initialization")) {

        return;
    }

    const auto type =
        G.find_type(
            identities.find(
                identities.root(),
                strings.find("T"),
                identity_kind::type));

    const auto object_identity =
        identities.find(
            identities.root(),
            strings.find("a"),
            identity_kind::object);

    const auto object =
        G.find_object(
            object_identity);

    const auto member =
        G.find_member(
            type,
            strings.find("param"));

    const auto* default_value =
        G.construction(
            type,
            member);

    object_initialization_record init;

    const bool has_init =
        G.initialization(
            {
                object_identity,
                endpoint_ref{member},
            },
            init);

    tests.expect(
        default_value != nullptr &&
        default_value->kind ==
            construction_kind::unsigned_integer &&
        default_value->bits() == 1 &&
        has_init &&
        init.value.kind ==
            construction_kind::unsigned_integer &&
        init.value.bits() == 7 &&
        G.initialization_count() == 1,
        "type default and object init remain distinct; last init wins");

    tests.expect(
        warnings.size() == 1 &&
        warnings[0].kind ==
            parser_warning_kind::
                duplicate_initialization &&
        warnings[0].file ==
            second_id &&
        warnings[0].source.offset ==
            second_text.find("param") &&
        warnings[0].source.length == 5,
        "duplicate object init emits warning at replacing target");

    const auto first_initializations =
        sources.root_initializations(
            first_id);

    const auto second_initializations =
        sources.root_initializations(
            second_id);

    tests.expect(
        first_initializations.size() == 1 &&
        second_initializations.size() == 1 &&
        first_initializations[0] ==
            object_endpoint{
                object_identity,
                endpoint_ref{member}} &&
        second_initializations[0] ==
            object_endpoint{
                object_identity,
                endpoint_ref{member}},
        "BUILD provenance keeps every root that produces the canonical init target");

    const auto second_contributions =
        sources.root(
            second_id);

    tests.expect(
        second_contributions.size() == 1 &&
        second_contributions[0].file ==
            second_id &&
        second_contributions[0].data.kind() ==
            source_data_kind::object &&
        second_contributions[0].data.slot() ==
            object_identity.slot(),
        "object init is provenance of its owning object");
}


void test_source_link_semantic_dependencies(
    test_state& tests) {

    const temporary_source header{
        "source_link_dependency_header",
        "struct T { int& in; int out; };\n"};

    const temporary_source source{
        "source_link_dependency_source",
        "T x;\n"
        "T y;\n"
        "x.in = y.out;\n"};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve Source link dependency roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    preprocessor_configuration configuration;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse Source link dependency fixture")) {

        return;
    }

    const auto type_identity =
        identities.find(
            identities.root(),
            strings.find("T"),
            identity_kind::type);

    const auto x_identity =
        identities.find(
            identities.root(),
            strings.find("x"),
            identity_kind::object);

    const auto y_identity =
        identities.find(
            identities.root(),
            strings.find("y"),
            identity_kind::object);

    const auto type =
        G.find_type(
            type_identity);

    const auto x =
        G.find_object(
            x_identity);

    const auto y =
        G.find_object(
            y_identity);

    const auto dependencies =
        sources.root_dependencies(
            source_id);

    const auto type_dependents =
        sources.dependents(
            source_dependency_ref::type(
                type_identity));

    const auto x_dependents =
        sources.dependents(
            source_dependency_ref::object(
                x_identity));

    const auto y_dependents =
        sources.dependents(
            source_dependency_ref::object(
                y_identity));

    tests.expect(
        type &&
        x &&
        y &&
        dependencies.size() == 3 &&
        dependencies[0] ==
            source_dependency_ref::type(
                type_identity) &&
        dependencies[1] ==
            source_dependency_ref::object(
                x_identity) &&
        dependencies[2] ==
            source_dependency_ref::object(
                y_identity) &&
        type_dependents.size() == 1 &&
        type_dependents[0] == source_id &&
        x_dependents.size() == 1 &&
        x_dependents[0] == source_id &&
        y_dependents.size() == 1 &&
        y_dependents[0] == source_id,
        "Source link records record-layout and object dependencies");
}

void test_source_link_failure_provenance(
    test_state& tests) {

    const temporary_source header{
        "source_link_failure_header",
        "struct T { int& in; int a; int b; };\n"};

    const temporary_source source{
        "source_link_failure_source",
        "T x;\n"
        "T y;\n"
        "x.in = y.a;\n"
        "x.in = y.b;\n"};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve Source link provenance roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map provenance;
    preprocessor_configuration configuration;
    parser_failure failure;

    tests.expect(
        !succeeded(
            parse_semantic_project(
                files,
                lexical,
                roots.size(),
                configuration,
                strings,
                identities,
                G,
                provenance,
                &failure)),
        "reject conflicting Source link");

    const auto contributions =
        provenance.contribution_entries();

    tests.expect(
        !provenance.finalized() &&
        G.link_count() == 1 &&
        contributions.size() == 4 &&
        contributions[0].file == header_id &&
        contributions[1].file == source_id &&
        contributions[2].file == source_id &&
        contributions[3].file == source_id,
        "failed Source link operation adds no provenance");
}


void test_declarator_arrays(
    test_state& tests) {

    const std::string header_text{
        "struct T {\n"
        "    int values[2][3];\n"
        "    int* pointers[4];\n"
        "    int (*row)[3];\n"
        "    int (&view)[2][3] = values;\n"
        "    int out[4];\n"
        "    int (&in)[4] = out;\n"
        "};\n"};

    const std::string source_text{
        "T a;\n"
        "T b;\n"
        "T objects[2];\n"
        "b.in = a.out;\n"};

    const temporary_source header{
        "declarator_array_header",
        header_text};

    const temporary_source source{
        "declarator_array_source",
        source_text};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve declarator-array roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse bounded arrays and parenthesized declarators")) {

        return;
    }

    const auto type =
        G.find_type(
            identities.find(
                identities.root(),
                strings.find("T"),
                identity_kind::type));

    if (!tests.expect(
            static_cast<bool>(
                type),
            "resolve declarator-array record")) {

        return;
    }

    const auto member_type =
        [&](std::string_view name,
            type_ref& output,
            member_index& member) {

            member =
                G.find_member(
                    type,
                    strings.find(name));

            const auto* value =
                G.member(
                    type,
                    member);

            if (value == nullptr) {
                return false;
            }

            output = value->type;
            return true;
        };

    const auto derived_is =
        [&](type_ref value,
            derived_type_kind kind,
            std::uint64_t payload,
            type_ref& child) {

            derived_type_record derived;

            if (!G.derived(
                    value,
                    derived) ||
                derived.kind != kind ||
                derived.payload != payload) {

                return false;
            }

            child = derived.child;
            return true;
        };

    const auto is_int =
        [&](type_ref value) {

            intrinsic_type intrinsic;

            return G.intrinsic(
                       value,
                       intrinsic) &&
                intrinsic ==
                    intrinsic_type::signed_int;
        };

    type_ref values_type;
    type_ref pointers_type;
    type_ref row_type;
    type_ref view_type;
    type_ref out_type;
    type_ref in_type;

    member_index values_member;
    member_index pointers_member;
    member_index row_member;
    member_index view_member;
    member_index out_member;
    member_index in_member;

    if (!tests.expect(
            member_type(
                "values",
                values_type,
                values_member) &&
            member_type(
                "pointers",
                pointers_type,
                pointers_member) &&
            member_type(
                "row",
                row_type,
                row_member) &&
            member_type(
                "view",
                view_type,
                view_member) &&
            member_type(
                "out",
                out_type,
                out_member) &&
            member_type(
                "in",
                in_type,
                in_member),
            "resolve declarator-array members")) {

        return;
    }

    type_ref child;
    type_ref leaf;

    tests.expect(
        derived_is(
            values_type,
            derived_type_kind::bounded_array,
            2,
            child) &&
        derived_is(
            child,
            derived_type_kind::bounded_array,
            3,
            leaf) &&
        is_int(leaf),
        "multidimensional array preserves C++ bound order");

    tests.expect(
        derived_is(
            pointers_type,
            derived_type_kind::bounded_array,
            4,
            child) &&
        derived_is(
            child,
            derived_type_kind::pointer,
            0,
            leaf) &&
        is_int(leaf),
        "array of pointers binds suffix outside pointer prefix");

    tests.expect(
        derived_is(
            row_type,
            derived_type_kind::pointer,
            0,
            child) &&
        derived_is(
            child,
            derived_type_kind::bounded_array,
            3,
            leaf) &&
        is_int(leaf),
        "parenthesized declarator distinguishes pointer to array");

    type_ref view_array;
    type_ref view_inner;

    tests.expect(
        derived_is(
            view_type,
            derived_type_kind::lvalue_reference,
            0,
            view_array) &&
        derived_is(
            view_array,
            derived_type_kind::bounded_array,
            2,
            view_inner) &&
        derived_is(
            view_inner,
            derived_type_kind::bounded_array,
            3,
            leaf) &&
        is_int(leaf),
        "reference to multidimensional array preserves native type shape");

    type_ref in_array;

    tests.expect(
        derived_is(
            out_type,
            derived_type_kind::bounded_array,
            4,
            child) &&
        is_int(child) &&
        derived_is(
            in_type,
            derived_type_kind::lvalue_reference,
            0,
            in_array) &&
        in_array == out_type,
        "whole-array reference uses exact array TypeRef");

    const auto* view_binding =
        G.construction(
            type,
            view_member);

    const auto* in_binding =
        G.construction(
            type,
            in_member);

    tests.expect(
        view_binding != nullptr &&
        view_binding->kind ==
            construction_kind::member_binding &&
        view_binding->operand ==
            values_member.value() + 1 &&
        in_binding != nullptr &&
        in_binding->kind ==
            construction_kind::member_binding &&
        in_binding->operand ==
            out_member.value() + 1,
        "array-reference defaults normalize to member bindings");

    const auto objects =
        G.find_object(
            identities.find(
                identities.root(),
                strings.find("objects"),
                identity_kind::object));

    const auto* object =
        G.find(objects);

    type_ref object_element;
    type_handle object_record;

    tests.expect(
        object != nullptr &&
        derived_is(
            object->type,
            derived_type_kind::bounded_array,
            2,
            object_element) &&
        G.named(
            object_element,
            object_record) &&
        object_record == type,
        "Project object may be a bounded array of records");

    tests.expect(
        G.link_count() == 1,
        "whole-array static link binds reference-to-array target");
}

void test_invalid_array_declarators(
    test_state& tests) {

    const auto reject =
        [&](std::string_view label,
            std::string text,
            parser_failure_kind expected_kind,
            std::string_view expected_detail,
            std::string_view marker) {

            const temporary_source source{
                label,
                text};

            parser_failure failure;

            const auto status =
                parse_file(
                    tests,
                    source.path(),
                    failure);

            tests.expect(
                status ==
                    server_status::
                        project_configuration_invalid &&
                failure.kind ==
                    expected_kind &&
                failure.file &&
                failure.source.offset ==
                    text.find(marker) &&
                failure.detail ==
                    expected_detail,
                label);
        };

    reject(
        "array_of_references",
        "struct Bad { int& values[4]; };\n",
        parser_failure_kind::semantic,
        "Arrays of references are not valid C++",
        "[");

    reject(
        "unbounded_array",
        "struct Bad { int values[]; };\n",
        parser_failure_kind::unsupported,
        "Unbounded arrays are not implemented",
        "[");

    reject(
        "zero_array_bound",
        "struct Bad { int values[0]; };\n",
        parser_failure_kind::semantic,
        "Array bound must be greater than zero",
        "0");

    reject(
        "array_bound_expression",
        "struct Bad { int values[2 + 2]; };\n",
        parser_failure_kind::unsupported,
        "Array bound expressions are not implemented",
        "+");
}


void test_subobject_link_endpoints(
    test_state& tests) {

    const std::string header_text{
        "struct T {\n"
        "    int values[2][3];\n"
        "    int& in;\n"
        "};\n"};

    const std::string source_text{
        "T a;\n"
        "T objects[2];\n"
        "objects[1].in = a.values[1][2];\n"
        "a.in = objects[0].values[0][1];\n"};

    const temporary_source header{
        "subobject_link_header",
        header_text};

    const temporary_source source{
        "subobject_link_source",
        source_text};

    file_context files;
    lexical_generation lexical;

    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve subobject-link roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    if (!tests.expect(
            succeeded(
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure)),
            "parse indexed subobject static links")) {

        return;
    }

    tests.expect(
        G.link_count() == 2 &&
        G.endpoint_path_count() == 3,
        "indexed endpoints intern only complex canonical paths");

    const auto links =
        G.link_entries();

    if (!tests.expect(
            links.size() == 2,
            "resolve indexed subobject links from dense G storage")) {

        return;
    }

    const auto& first_link =
        links[0];

    const auto& second_link =
        links[1];

    if (!tests.expect(
            first_link.target.member.is_path() &&
            first_link.source.member.is_path() &&
            second_link.target.member.is_member() &&
            second_link.source.member.is_path(),
            "direct and path endpoints preserve compact link representation")) {

        return;
    }

    endpoint_path_record target_path;
    endpoint_path_record source_path;

    const auto target_steps =
        G.endpoint_path_steps(
            first_link.target.member.path());

    const auto source_steps =
        G.endpoint_path_steps(
            first_link.source.member.path());

    tests.expect(
        G.endpoint_path(
            first_link.target.member.path(),
            target_path) &&
        G.endpoint_path(
            first_link.source.member.path(),
            source_path) &&
        target_steps.size() == 2 &&
        target_steps[0].kind ==
            endpoint_path_step_kind::array_index &&
        target_steps[0].value == 1 &&
        target_steps[1].kind ==
            endpoint_path_step_kind::member &&
        source_steps.size() == 3 &&
        source_steps[0].kind ==
            endpoint_path_step_kind::member &&
        source_steps[1].kind ==
            endpoint_path_step_kind::array_index &&
        source_steps[1].value == 1 &&
        source_steps[2].kind ==
            endpoint_path_step_kind::array_index &&
        source_steps[2].value == 2,
        "subobject path order matches source spelling");
}

void test_subobject_link_diagnostics(
    test_state& tests) {

    const std::string header_text{
        "struct T { int a[2]; int& in; };\n"};

    const auto reject =
        [&](std::string_view label,
            std::string source_text,
            parser_failure_kind kind,
            std::string_view detail,
            std::string_view marker) {

            const temporary_source header{
                std::string{label} +
                    "_header",
                header_text};

            const temporary_source source{
                std::string{label} +
                    "_source",
                source_text};

            file_context files;
            lexical_generation lexical;

            file_id header_id;
            file_id source_id;

            if (!tests.expect(
                    succeeded(
                        files.resolve(
                            header.path(),
                            file_kind::header,
                            header_id)) &&
                    succeeded(
                        files.resolve(
                            source.path(),
                            file_kind::source,
                            source_id)),
                    std::string{label} +
                        " resolve roots")) {

                return;
            }

            const std::array<file_id, 2> roots{
                header_id,
                source_id};

            if (!prepare_all_roots(
                    tests,
                    files,
                    lexical,
                    roots)) {

                return;
            }

            preprocessor_configuration configuration;
            string_table strings;
            identity_space identities{strings};
            graph G;
            source_map sources;
            parser_failure failure;

            const auto status =
                parse_semantic_project(
                    files,
                    lexical,
                    roots.size(),
                    configuration,
                    strings,
                    identities,
                    G,
                    sources,
                    &failure);

            tests.expect(
                status ==
                    server_status::
                        project_configuration_invalid &&
                failure.kind ==
                    kind &&
                failure.file ==
                    source_id &&
                failure.source.offset ==
                    source_text.find(marker) &&
                failure.detail ==
                    detail,
                label);
        };

    reject(
        "subobject_link_out_of_bounds",
        "T x;\nx.in = x.a[2];\n",
        parser_failure_kind::semantic,
        "Array link index is outside the declared bound",
        "2]");

    reject(
        "subobject_link_index_expression",
        "T x;\nx.in = x.a[0 + 1];\n",
        parser_failure_kind::unsupported,
        "Array link index expressions are not implemented",
        "+");
}

void test_semantic_type_diagnostics(
    test_state& tests) {

    {
        const std::string text{
            "static Missing value;\n"};

        const temporary_source source{
            "undeclared_object_type",
            text};

        parser_failure failure;

        const auto status =
            parse_file(
                tests,
                source.path(),
                failure);

        tests.expect(
            status ==
                server_status::project_configuration_invalid &&
            failure.kind ==
                parser_failure_kind::semantic &&
            failure.file &&
            failure.source.offset ==
                text.find("Missing") &&
            failure.source.length == 7 &&
            failure.detail ==
                "Named type is not declared in the visible semantic scope",
            "undeclared object type keeps precise source range");
    }

    {
        const std::string text{
            "struct A {\n"
            "    int out;\n"
            "    double& in = out;\n"
            "};\n"};

        const temporary_source source{
            "reference_member_type_mismatch",
            text};

        parser_failure failure;

        const auto status =
            parse_file(
                tests,
                source.path(),
                failure);

        tests.expect(
            status ==
                server_status::project_configuration_invalid &&
            failure.kind ==
                parser_failure_kind::semantic &&
            failure.file &&
            failure.source.offset ==
                text.rfind("out") &&
            failure.source.length == 3 &&
            failure.detail ==
                "Reference binding type does not match bound member type",
            "reference mismatch reports bound member token");
    }

    {
        const std::string text{
            "static int source;\n"
            "struct A {\n"
            "    double& in;\n"
            "    A() : in(source) {}\n"
            "};\n"};

        const temporary_source source{
            "constructor_reference_type_mismatch",
            text};

        parser_failure failure;

        const auto status =
            parse_file(
                tests,
                source.path(),
                failure);

        tests.expect(
            status ==
                server_status::project_configuration_invalid &&
            failure.kind ==
                parser_failure_kind::semantic &&
            failure.file &&
            failure.source.offset ==
                text.rfind("source") &&
            failure.source.length == 6 &&
            failure.detail ==
                "Reference binding type does not match bound object type",
            "constructor mismatch reports source token");
    }

{
    const std::string text{
        "struct T { int value; };\n"
        "static T x = 7;\n"};

    const temporary_source source{
        "record_object_scalar_initializer",
        text};

    parser_failure failure;

    const auto status =
        parse_file(
            tests,
            source.path(),
            failure);

    tests.expect(
        status ==
            server_status::project_configuration_invalid &&
        failure.kind ==
            parser_failure_kind::semantic &&
        failure.file &&
        failure.source.offset ==
            text.rfind("7") &&
        failure.source.length == 1 &&
        failure.detail ==
            "Object initializer is not compatible with target type",
        "record object rejects scalar initializer at literal");
}

{
    const std::string text{
        "struct T { int value = 1.5; };\n"};

    const temporary_source source{
        "integral_member_real_initializer",
        text};

    parser_failure failure;

    const auto status =
        parse_file(
            tests,
            source.path(),
            failure);

    tests.expect(
        status ==
            server_status::project_configuration_invalid &&
        failure.kind ==
            parser_failure_kind::semantic &&
        failure.file &&
        failure.source.offset ==
            text.find("1.5") &&
        failure.source.length == 3 &&
        failure.detail ==
            "Initializer is not compatible with target type",
        "integral member rejects real initializer at literal");
}

    {
        const std::string header_text{
            "struct T { double& in; int out; };\n"};

        const std::string source_text{
            "T x;\n"
            "T y;\n"
            "x.in = y.out;\n"};

        const temporary_source header{
            "link_type_mismatch_header",
            header_text};

        const temporary_source source{
            "link_type_mismatch_source",
            source_text};

        file_context files;
        lexical_generation lexical;
        file_id header_id;
        file_id source_id;

        if (!tests.expect(
                succeeded(
                    files.resolve(
                        header.path(),
                        file_kind::header,
                        header_id)) &&
                succeeded(
                    files.resolve(
                        source.path(),
                        file_kind::source,
                        source_id)),
                "resolve link mismatch roots")) {

            return;
        }

        const std::array<file_id, 2> roots{
            header_id,
            source_id};

        if (!prepare_all_roots(
                tests,
                files,
                lexical,
                roots)) {

            return;
        }

        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;

        const auto status =
            parse_semantic_project(
                files,
                lexical,
                roots.size(),
                configuration,
                strings,
                identities,
                G,
                sources,
                &failure);

        tests.expect(
            status ==
                server_status::project_configuration_invalid &&
            failure.kind ==
                parser_failure_kind::semantic &&
            failure.file == source_id &&
            failure.source.offset ==
                source_text.rfind("out") &&
            failure.source.length == 3 &&
            failure.detail ==
                "Link source type does not match target reference type",
            "link mismatch reports source member token");
    }

{
    const std::string header_text{
        "struct T { int out; int& in = out; };\n"};

    const std::string source_text{
        "T x;\n"
        "T y;\n"
        "x.in = y.out;\n"};

    const temporary_source header{
        "link_default_override_header",
        header_text};

    const temporary_source source{
        "link_default_override_source",
        source_text};

    file_context files;
    lexical_generation lexical;
    file_id header_id;
    file_id source_id;

    if (!tests.expect(
            succeeded(
                files.resolve(
                    header.path(),
                    file_kind::header,
                    header_id)) &&
            succeeded(
                files.resolve(
                    source.path(),
                    file_kind::source,
                    source_id)),
            "resolve default-override link roots")) {

        return;
    }

    const std::array<file_id, 2> roots{
        header_id,
        source_id};

    if (!prepare_all_roots(
            tests,
            files,
            lexical,
            roots)) {

        return;
    }

    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;

    const auto status =
        parse_semantic_project(
            files,
            lexical,
            roots.size(),
            configuration,
            strings,
            identities,
            G,
            sources,
            &failure);

    const auto type =
        G.find_type(
            identities.find(
                identities.root(),
                strings.find("T"),
                identity_kind::type));

    const auto input =
        G.find_member(
            type,
            strings.find("in"));

    const auto* default_binding =
        G.construction(
            type,
            input);

    tests.expect(
        succeeded(status) &&
        G.link_count() == 1 &&
        default_binding != nullptr &&
        default_binding->kind ==
            construction_kind::member_binding,
        "per-object link preserves and overrides the type-level default binding");
}

    {
        const std::string header_text{
            "struct T { int value; };\n"};

        const std::string source_text{
            "T x;\n"
            "T y;\n"
            "x.value = y.value;\n"};

        const temporary_source header{
            "link_target_value_header",
            header_text};

        const temporary_source source{
            "link_target_value_source",
            source_text};

        file_context files;
        lexical_generation lexical;
        file_id header_id;
        file_id source_id;

        if (!tests.expect(
                succeeded(
                    files.resolve(
                        header.path(),
                        file_kind::header,
                        header_id)) &&
                succeeded(
                    files.resolve(
                        source.path(),
                        file_kind::source,
                        source_id)),
                "resolve non-reference link roots")) {

            return;
        }

        const std::array<file_id, 2> roots{
            header_id,
            source_id};

        if (!prepare_all_roots(
                tests,
                files,
                lexical,
                roots)) {

            return;
        }

        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;

        const auto status =
            parse_semantic_project(
                files,
                lexical,
                roots.size(),
                configuration,
                strings,
                identities,
                G,
                sources,
                &failure);

        tests.expect(
            status ==
                server_status::project_configuration_invalid &&
            failure.kind ==
                parser_failure_kind::unsupported &&
            failure.file == source_id &&
            failure.source.offset ==
                source_text.find("y.value") &&
            failure.source.length == 1 &&
            failure.detail ==
                "Source value initialization requires a scalar constant",
            "Source value initialization rejects value-to-value copy");
    }
}


void test_source_base_reference_bindings(test_state& tests) {
    const struct { const char* source; bool valid; } cases[] = {
        {"Derived d; Derived& input; input=d; Holder h; h.ref=input; h.ref.value=17; Base& alias; alias=d; alias.value=19;", true},
        {"Base d; const Base& ref; ref=d;", true},
        {"const Base d; Base& ref; ref=d;", false},
        {"Ambiguous d; Holder h; h.ref=d;", false},
        {"Private d; Holder h; h.ref=d;", false},
        {"Prefix d; Holder h; h.ref=d;", false},
        {"Base d; Derived& ref; ref=d;", false},
        {"Derived d; Holder h; h.ref=d; int values[2]; int* p; p=values; *p=5;", true},
    };
    for (const auto& item : cases) {
        const temporary_source header{"source_base_reference_header",
            "struct Prefix { int pad=123; }; struct Base { int value=7; }; struct Mid : Base {}; struct Derived : Prefix, Mid {}; "
            "struct Left : Base {}; struct Right : Base {}; struct Ambiguous : Left, Right {}; class Private : private Base {}; struct Holder { Base& ref; };"};
        const temporary_source source{"source_base_reference_source", item.source};
        file_context files;
        lexical_generation lexical;
        std::array<file_id, 2> roots;
        if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
            succeeded(files.resolve(source.path(), file_kind::source, roots[1])), "resolve base-reference fixture")) return;
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        tests.expect(succeeded(status) == item.valid, "derived-to-base Source reference binding validation");
        if (succeeded(status) != item.valid) std::cerr << item.source << " : " << failure.detail << '\n';
        if (succeeded(status) && std::string_view{item.source}.starts_with("Derived d; Derived&")) {
            bool found = false;
            for (const auto& link : G.link_entries()) {
                if (!link.source.member.is_path()) continue;
                const auto steps = G.endpoint_path_steps(link.source.member.path());
                if (steps.size() == 3 && steps[0].kind == endpoint_path_step_kind::dereference &&
                    steps[1].kind == endpoint_path_step_kind::base && steps[1].value == 1 &&
                    steps[2].kind == endpoint_path_step_kind::base) found = true;
            }
            tests.expect(found, "base reference source preserves dereference and both base offsets");
        }
    }
}

void test_source_pointer_addresses(test_state& tests) {
    const struct { const char* source; bool valid; } cases[] = {
        {"Derived d; Link link; link.From=&d; link.value=&d.value; *link.value=17; link.typed=&d; link.typed->value=23; (*link.typed).value=29; int* top=&d.value; int* copy; copy=top; int** pp=&copy; **pp=31; int& alias; alias=*top;", true},
        {"Derived d; Link link; link.value=&d;", false},
        {"Derived d; d.value=&d.value;", false},
        {"Derived d; *d.value=1;", false},
        {"const int x=1; int* p; p=&x;", false},
        {"const int x=1; const int* p; p=&x;", true},
        {"const int x=1; const int* p; p=&x; *p=2;", false},
        {"Ambiguous d; Link link; link.From=&d;", false},
        {"Private d; Link link; link.From=&d;", false},
        {"Derived d; void* p=&d;", true},
        {"int x; int* const p=&x; *p=3;", true},
        {"int x; int* const p=&x; p=&x;", false},
        {"int x; int* p; p=nullptr; p=&x;", false},
        {"int x; int* p; p=&x; p=nullptr;", false},
    };
    for (const auto& item : cases) {
        const temporary_source header{"source_pointer_addresses_header",
            "struct SimObject {}; struct Prefix { int pad=123; }; struct Leaf : SimObject { int value=7; }; struct Derived : Prefix, Leaf {}; "
            "struct Left : Leaf {}; struct Right : Leaf {}; struct Ambiguous : Left, Right {}; class Private : private Leaf {}; "
            "struct Link { SimObject* From; int* value; Leaf* typed; };"};
        const temporary_source source{"source_pointer_addresses_source", item.source};
        file_context files;
        lexical_generation lexical;
        std::array<file_id, 2> roots;
        if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
            succeeded(files.resolve(source.path(), file_kind::source, roots[1])), "resolve pointer-address fixture")) return;
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        preprocessor_configuration configuration;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        parser_failure failure;
        const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
            strings, identities, G, sources, &failure, nullptr, nullptr, true);
        tests.expect(succeeded(status) == item.valid, "Source address, dereference and pointer conversion validation");
        if (succeeded(status) != item.valid) std::cerr << item.source << " : " << failure.detail << '\n';
    }
}

void test_source_array_reference_indices(test_state& tests) {
    for (const bool frontend_v2 : {false, true}) {
        for (const auto target : {"a.view[1][2].value", "a.view[2][0].value", "a.view[0][3].value", "a.ptr[0].value"}) {
            const bool valid = std::string_view{target} == "a.view[1][2].value";
            const temporary_source header{"array_reference_indices_header",
                "struct Leaf { int value; }; struct Base { Leaf data[2][3]; Leaf (&view)[2][3]; Leaf* ptr; int& sink; Base():view(data){} }; struct Root : Base {};"};
            const temporary_source source{"array_reference_indices_source", std::string{"Root a; Root b; "} + target +
                "=7; a.sink=b.view[1][0].value;"};
            file_context files;
            lexical_generation lexical;
            std::array<file_id, 2> roots;
            if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
                succeeded(files.resolve(source.path(), file_kind::source, roots[1])), "resolve array reference fixture")) return;
            if (!prepare_all_roots(tests, files, lexical, roots)) return;
            preprocessor_configuration configuration;
            string_table strings;
            identity_space identities{strings};
            graph G;
            source_map sources;
            parser_failure failure;
            const auto status = parse_semantic_project(files, lexical, roots.size(), configuration,
                strings, identities, G, sources, &failure, nullptr, nullptr, frontend_v2);
            tests.expect(succeeded(status) == valid, "array-reference index bounds and pointer rejection");
            if (succeeded(status) != valid) std::cerr << "array ref backend=" << frontend_v2 << " target=" << target << " detail=" << failure.detail << '\n';
            if (!valid || !succeeded(status)) continue;
            tests.expect(G.initialization_count() == 1 && G.link_count() == 1,
                "array references support assignment destinations and Source operands");
            const auto steps = G.endpoint_path_steps(G.initialization_entries()[0].target.member.path());
            tests.expect(steps.size() == 6 && steps[0].kind == endpoint_path_step_kind::base &&
                steps[2].kind == endpoint_path_step_kind::dereference &&
                steps[3].kind == endpoint_path_step_kind::array_index && steps[3].value == 1 &&
                steps[4].kind == endpoint_path_step_kind::array_index && steps[4].value == 2,
                "reference-to-multidimensional-array path dereferences before indexing");
            source_endpoint_resolver resolver{G};
            const std::array<source_bound_selector, 4> selectors{{
                {source_selector_kind::member, strings.find("view"), 0},
                {source_selector_kind::index, {}, 1}, {source_selector_kind::index, {}, 2},
                {source_selector_kind::member, strings.find("value"), 0}}};
            source_endpoint_result resolved;
            source_endpoint_resolver::failure error;
            std::size_t failed = 0;
            const auto who = identities.find(identities.root(), strings.find("a"), identity_kind::object);
            tests.expect(succeeded(resolver.resolve({who, selectors}, resolved, error, failed)) &&
                resolved.endpoint.path.size() == steps.size() &&
                std::equal(steps.begin(), steps.end(), resolved.endpoint.path.begin()),
                "read-only and Source parser array-reference paths agree");
        }
    }
}

void test_source_v2_assignment_dispatch(test_state& tests) {
    const temporary_source header{"source_dispatch_header",
        "struct Signal { int value; }; struct Array {}; namespace Space {}"};
    const temporary_source source{"source_dispatch_source",
        "Signal Signal; Signal other; Signal.value = 7; other.value = 8;\n"
        "int Space; Space = 9; int Array[2]; Array[1] = 10;\n"};
    file_context files;
    lexical_generation lexical;
    file_id header_id, source_id;
    if (!tests.expect(
            succeeded(files.resolve(header.path(), file_kind::header, header_id)) &&
            succeeded(files.resolve(source.path(), file_kind::source, source_id)),
            "resolve Source dispatch roots")) return;
    const std::array roots{header_id, source_id};
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    const auto status = parse_semantic_project(files, lexical, roots.size(),
        configuration, strings, identities, G, sources, &failure,
        nullptr, nullptr, true);
    tests.expect(succeeded(status) && G.object_count() == 4 &&
            G.initialization_count() == 4,
        "Source dispatch preserves declarations and member/array/scalar assignments "
        "when object names also name Header types or namespaces");
}

void test_source_v2_cross_root_endpoints(test_state& tests) {
    const temporary_source header{"source_endpoint_header",
        "struct Leaf { int value; int values[3]; char name[5];\n"
        "int prefix00_left_payload_suffix00; int prefix00_rite_payload_suffix00; };\n"
        "struct Base { Leaf leaf; }; struct Root : Base { Leaf& ref; };\n"};
    const temporary_source first{"source_endpoint_first",
        "Root a; Leaf leaf; int numbers[3];\n"
        "a.leaf.value = 1; a.leaf /* ; first */ .values[1] = 2; a.ref = leaf;\n"
        "a.ref.value = 3; a.leaf.name = \"a\"; numbers[1] = 5;\n"
        "a.leaf.prefix00_left_payload_suffix00 = 11;\n"
        "a.leaf.prefix00_rite_payload_suffix00 = 12;\n"};
    const std::string second_text =
        "extern Root a; extern Leaf leaf; Root b; int other_numbers[3];\n"
        "b.leaf /* ; second */ .value = 4; b.leaf.values[1] = 5; b.ref = leaf;\n"
        "b.ref.value = 6; b.leaf.name = \"b\"; other_numbers [1] = 6;\n"
        "b.leaf.prefix00_left_payload_suffix00 = 13;\n"
        "b.leaf.prefix00_rite_payload_suffix00 = 14;\n"
        "a.leaf.value = 7;\n";
    const temporary_source second{"source_endpoint_second", second_text};
    file_context files;
    lexical_generation lexical;
    std::array<file_id, 3> roots;
    if (!tests.expect(
            succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
            succeeded(files.resolve(first.path(), file_kind::source, roots[1])) &&
            succeeded(files.resolve(second.path(), file_kind::source, roots[2])),
            "resolve cross-root Source endpoints")) return;
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    std::vector<parser_warning> warnings;
    semantic_parse_telemetry telemetry;
    const auto status = parse_semantic_project(files, lexical, roots.size(),
        configuration, strings, identities, G, sources, &failure,
        &warnings, &telemetry, true);
    if (!tests.expect(succeeded(status), "parse inherited/array/reference Source endpoints")) {
        std::cerr << failure.detail << '\n';
        return;
    }
    tests.expect(G.object_count() == 5 && G.link_count() == 2 &&
            G.initialization_count() == 14,
        "cross-root endpoints preserve separate object targets and string-array writes");
    const auto identity = [&](const char* name, identity_kind kind) {
        return identities.find(identities.root(), strings.find(name), kind);
    };
    const auto base_id = identity("Base", identity_kind::type);
    const auto base = G.find_type(base_id);
    const auto leaf = G.find_type(identity("Leaf", identity_kind::type));
    const auto root = G.find_type(identity("Root", identity_kind::type));
    const std::array<endpoint_path_step, 3> steps{{
        {0, endpoint_path_step_kind::base, {}},
        {G.find_member(base, strings.find("leaf")).value(), endpoint_path_step_kind::member, {}},
        {G.find_member(leaf, strings.find("value")).value(), endpoint_path_step_kind::member, {}}}};
    endpoint_path_handle path;
    object_initialization_record a, b;
    tests.expect(succeeded(G.intern_endpoint_path(G.named(root), steps, path)) &&
            G.initialization({identity("a", identity_kind::object), endpoint_ref::from_path(path)}, a) &&
            G.initialization({identity("b", identity_kind::object), endpoint_ref::from_path(path)}, b) &&
            a.value.bits() == 7 && b.value.bits() == 4,
        "same typed path uses each current WHO and last initialization wins");
    const auto dependencies = sources.root_dependencies(roots[2]);
    tests.expect(std::find(dependencies.begin(), dependencies.end(),
            source_dependency_ref::type(base_id)) != dependencies.end(),
        "second Source root retains inherited owner dependency");
    tests.expect(warnings.size() == 1 && warnings[0].file == roots[2] &&
            warnings[0].source.offset == second_text.rfind("value") &&
            warnings[0].source.length == 5,
        "cross-root replacement warning uses current member location");

    const auto path_count = G.endpoint_path_count();
    const auto initialization_count = G.initialization_count();
    std::uint64_t lookups = 0;
    source_endpoint_resolver resolver{static_cast<const graph&>(G), &lookups};
    type_ref object_type;
    derived_type_record array_type;
    type_handle record_type;
    bool dereference = false;
    const auto* array_member = G.member(leaf, G.find_member(leaf, strings.find("values")));
    const auto* reference_member = G.member(root, G.find_member(root, strings.find("ref")));
    tests.expect(resolver.object_type(identity("a", identity_kind::object), object_type) &&
            object_type == G.named(root) && array_member &&
            resolver.array_type(array_member->type, array_type) && array_type.payload == 3 &&
            reference_member && resolver.record_type(reference_member->type, record_type, dereference) &&
            dereference && record_type == leaf,
        "read-only resolver selects object types, arrays and reference referents");
    source_endpoint_resolver::failure error;
    member_index resolved_member;
    type_handle owner;
    type_ref resolved_type;
    std::vector<endpoint_path_step> ancestry;
    tests.expect(succeeded(resolver.resolve_member(root, strings.find("leaf"),
            resolved_member, owner, resolved_type, ancestry, error)) &&
            error == source_endpoint_resolver::failure::none && owner == base &&
            resolved_member == G.find_member(base, strings.find("leaf")) &&
            resolved_type == G.named(leaf) && ancestry.size() == 1 &&
            ancestry[0].kind == endpoint_path_step_kind::base && ancestry[0].value == 0,
        "read-only resolver returns WHO type and inherited local ancestry");
    const auto uncached_lookups = lookups;
    ancestry.assign(1, endpoint_path_step{2, endpoint_path_step_kind::array_index, {}});
    tests.expect(succeeded(resolver.resolve_member(root, strings.find("leaf"),
            resolved_member, owner, resolved_type, ancestry, error)) &&
            lookups == uncached_lookups && ancestry.size() == 2 &&
            ancestry[0].kind == endpoint_path_step_kind::array_index &&
            ancestry[0].value == 2 && ancestry[1].kind == endpoint_path_step_kind::base,
        "resolver cache appends ancestry to each caller's local prefix");
    ancestry.clear();
    tests.expect(!succeeded(resolver.resolve_member(root, strings.find("numbers"),
            resolved_member, owner, resolved_type, ancestry, error)) &&
            error == source_endpoint_resolver::failure::member_missing &&
            !resolved_member && !owner && !resolved_type && ancestry.empty(),
        "read-only resolver reports missing member without stale outputs");
    const std::array<source_bound_selector, 3> array_selectors{{
        {source_selector_kind::member, strings.find("leaf"), 0},
        {source_selector_kind::member, strings.find("values"), 0},
        {source_selector_kind::index, {}, 1}}};
    const std::array<source_bound_selector, 2> reference_selectors{{
        {source_selector_kind::member, strings.find("ref"), 0},
        {source_selector_kind::member, strings.find("value"), 0}}};
    const std::array<source_bound_selector, 2> invalid_selectors{{
        {source_selector_kind::member, strings.find("leaf"), 0},
        {source_selector_kind::member, strings.find("numbers"), 0}}};
    const std::array<source_endpoint_request, 3> requests{{
        {identity("a", identity_kind::object), array_selectors},
        {identity("b", identity_kind::object), reference_selectors},
        {identity("a", identity_kind::object), invalid_selectors}}};
    struct resolution_results {
        std::array<source_endpoint_result, 3> values;
        std::array<server_status, 3> statuses;
        std::array<source_endpoint_resolver::failure, 3> errors;
        std::array<std::size_t, 3> positions;
    } serial, parallel;
    for (std::size_t i = 0; i < requests.size(); ++i)
        serial.statuses[i] = resolver.resolve(requests[i], serial.values[i], serial.errors[i], serial.positions[i]);
    struct resolution_job {
        const graph* catalog;
        const std::array<source_endpoint_request, 3>* requests;
        resolution_results* results;
    } job{&G, &requests, &parallel};
    execution_lanes workers;
    const auto started = workers.start(2);
    const auto executed = succeeded(started) ? workers.run(2,
        [](void* context, std::size_t lane) noexcept {
            auto& job = *static_cast<resolution_job*>(context);
            source_endpoint_resolver resolver{*job.catalog};
            for (auto i = lane; i < job.requests->size(); i += 2)
                job.results->statuses[i] = resolver.resolve((*job.requests)[i], job.results->values[i],
                    job.results->errors[i], job.results->positions[i]);
        }, &job) : started;
    bool identical = succeeded(executed);
    if (identical) for (std::size_t i = 0; i < requests.size(); ++i) {
        identical = identical && parallel.statuses[i] == serial.statuses[i] &&
            parallel.errors[i] == serial.errors[i] && parallel.positions[i] == serial.positions[i] &&
            parallel.values[i].object == serial.values[i].object &&
            parallel.values[i].endpoint.type == serial.values[i].endpoint.type &&
            parallel.values[i].endpoint.object_type == serial.values[i].endpoint.object_type &&
            parallel.values[i].endpoint.path == serial.values[i].endpoint.path &&
            parallel.values[i].dependencies == serial.values[i].dependencies;
    }
    tests.expect(identical && succeeded(serial.statuses[0]) && succeeded(serial.statuses[1]) &&
            serial.values[0].endpoint.path.size() == 4 && serial.values[1].endpoint.path.size() == 3 &&
            serial.errors[2] == source_endpoint_resolver::failure::member_missing && serial.positions[2] == 1,
        "bound WHO/selector requests resolve identically on isolated native worker contexts");
    auto out_of_range = array_selectors;
    out_of_range[2].index = 3;
    source_endpoint_result rejected;
    std::size_t rejected_position = 0;
    tests.expect(!succeeded(resolver.resolve({requests[0].object, out_of_range}, rejected,
            error, rejected_position)) && error == source_endpoint_resolver::failure::index_out_of_range &&
            rejected_position == 2,
        "bound request reports the failing array selector");
    tests.expect(!succeeded(resolver.resolve({{}, {}}, rejected, error, rejected_position)) &&
            error == source_endpoint_resolver::failure::object_missing && rejected.endpoint.path.empty() &&
            rejected.dependencies.empty(),
        "bound request reset removes prior paths and dependencies on invalid WHO");
    tests.expect(G.endpoint_path_count() == path_count &&
            G.initialization_count() == initialization_count && G.link_count() == 2,
        "read-only resolution does not intern paths or commit Graph writes");
}

void test_source_v2_owned_endpoint_paths(test_state& tests) {
    const temporary_source header{"owned_endpoint_header",
        "struct Cell { int values[3]; int& ref; };\n"
        "struct Root { Cell cells[2]; };\n"};
    const temporary_source source{"owned_endpoint_source",
        "Root a; Root b;\n"
        "a.cells[1].ref = b.cells[0].values[2];\n"
        "b.cells[0].ref = a.cells[1].values[1];\n"
        "a.cells[1].values[0] = 7;\n"
        "a.cells[1].ref = b.cells[1].values[0];\n"};
    file_context files;
    lexical_generation lexical;
    std::array<file_id, 2> roots;
    if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
            succeeded(files.resolve(source.path(), file_kind::source, roots[1])),
            "resolve owned endpoint roots")) return;
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    std::vector<parser_warning> warnings;
    if (!tests.expect(succeeded(parse_semantic_project(files, lexical, roots.size(),
            configuration, strings, identities, G, sources, &failure, &warnings,
            nullptr, true)), "parse independently owned endpoint operands")) return;
    const auto object = [&](const char* name) {
        return identities.find(identities.root(), strings.find(name), identity_kind::object);
    };
    const auto links = G.link_entries();
    if (!tests.expect(links.size() == 2, "owned endpoint link count")) return;
    const auto& first = links[0];
    const auto& second = links[1];
    tests.expect(first.target.object == object("a") && first.target.member.path().value() == 1 &&
            first.source.object == object("b") && first.source.member.path().value() == 5 &&
            second.target.object == object("b") && second.target.member.path().value() == 3 &&
            second.source.object == object("a") && second.source.member.path().value() == 4,
        "owned operands preserve target-before-source path order and reference rebinding");
    const auto target_path = G.endpoint_path_steps(first.target.member.path());
    const auto source_path = G.endpoint_path_steps(first.source.member.path());
    tests.expect(G.endpoint_path_count() == 5 && target_path.size() == 3 &&
            source_path.size() == 4 &&
            target_path[1].kind == endpoint_path_step_kind::array_index && target_path[1].value == 1 &&
            source_path[1].kind == endpoint_path_step_kind::array_index && source_path[1].value == 1 &&
            source_path[3].kind == endpoint_path_step_kind::array_index && source_path[3].value == 0,
        "reading the RHS retains the target path and reuses no operand buffer");
    const auto values = G.initialization_entries();
    tests.expect(values.size() == 1 && values[0].target.object == object("a") &&
            values[0].target.member.path().value() == 5 && values[0].value.bits() == 7 && warnings.size() == 1,
        "owned endpoint buffer reuse preserves scalar values and replacement warnings");
}

void test_source_v2_construction_window(test_state& tests) {
    const temporary_source header{"construction_window_header",
        "struct T { int value; int& ref; char name[4]; };\n"};
    std::string text = "T a; T b;\n";
#ifdef CW_SOURCE_LEXER_TOKENS_V2
    text += "/*" + std::string(70000, 'x') + "*/\n";
#endif
    for (unsigned i = 0; i < 130; ++i)
        text += "a.value = " + std::to_string(i) + "; a.ref = b.value;\n";
    text += "a.name = \"ok\"; T c; c.value = 9;\n"
        "namespace N { T d; d.value = 11; } a.value = 130;\n";
    const temporary_source source{"construction_window_source", text};
    file_context files;
    lexical_generation lexical;
#ifdef CW_SOURCE_TOKEN_ONLY_V2
    const temporary_source empty_source{"source_token_only_empty", "/* empty */"};
    std::array<file_id, 3> roots;
#else
    std::array<file_id, 2> roots;
#endif
    if (!tests.expect(succeeded(files.resolve(header.path(), file_kind::header, roots[0])) &&
            succeeded(files.resolve(source.path(), file_kind::source, roots[1])),
            "resolve construction-window roots")) return;
#ifdef CW_SOURCE_TOKEN_ONLY_V2
    if (!tests.expect(succeeded(files.resolve(empty_source.path(), file_kind::source, roots[2])),
            "resolve empty token-only Source")) return;
#endif
#ifdef CW_SOURCE_LEXER_TOKENS_V2
    if (!tests.expect(succeeded(prepare_source_lexical_state(files, lexical, nullptr,
            initial_lexical_scope::source_only)), "lexer emits ready PUBLISH Source tokens")) return;
    const auto ready_tokens = lexical.source_tokens(roots[1]);
    const auto expected_tokens = ready_tokens.size();
#ifdef CW_SOURCE_TOKEN_ONLY_V2
    lexical_stream reference_words;
    if (!tests.expect(succeeded(lexer::tokenize(roots[1], files.content(roots[1]), reference_words)),
            "lex compact reference outside token-only preparation")) return;
    const auto compact = reference_words.words();
    tests.expect(lexical.contains(roots[1]) && lexical.source_tokens_only(roots[1]) &&
            lexical.words(roots[1]).empty() && lexical.token_count(roots[1]) == expected_tokens,
        "Source token-only availability is independent of compact records");
    // No batch/predecoded setter: start() itself must install mandatory input.
    {
        preprocessor_configuration plain;
        string_table isolated_strings;
        semantic_input_telemetry direct_profile;
        semantic_input mandatory{files, lexical, plain, isolated_strings, &direct_profile};
        if (!tests.expect(succeeded(mandatory.start(roots[1], semantic_input_mode::source)),
                "start mandatory Source token input without preparation batch")) return;
        std::size_t count = 0;
        while (!mandatory.finished()) {
            semantic_token token;
            if (!tests.expect(succeeded(mandatory.next(token)), "consume mandatory Source input")) return;
            if (token.kind != token_kind::invalid) ++count;
        }
        tests.expect(count == expected_tokens && direct_profile.source_ready_cursor_token_count == expected_tokens,
            "missing optional batch never turns token-only Source into empty input");
        semantic_token empty_token;
        tests.expect(lexical.contains(roots[2]) && lexical.source_tokens_only(roots[2]) &&
                succeeded(mandatory.start(roots[2], semantic_input_mode::source)) &&
                succeeded(mandatory.next(empty_token)) && mandatory.finished() &&
                empty_token.kind == token_kind::invalid,
            "empty token-only Source remains available and reaches EOF without words");
    }
#else
    const auto compact = lexical.words(roots[1]);
#endif
    std::uint32_t word_offset = 0, source_offset = 0;
    for (const auto& ready : ready_tokens) {
        frontend_token decoded;
        if (!tests.expect(succeeded(decode_frontend_token(compact, roots[1], word_offset,
                source_offset, decoded)), "decode reference compact token")) return;
        tests.expect(ready.kind == decoded.kind && ready.source_offset == decoded.source_offset &&
            ready.source_length == decoded.source_length, "lexer ready token equals compact representation");
        if (ready.kind == token_kind::identifier) {
            const auto spelling = files.content(roots[1]).substr(ready.source_offset, ready.source_length);
            std::uint32_t hash = 2166136261u;
            for (const auto c : spelling) { hash ^= static_cast<unsigned char>(c); hash *= 16777619u; }
            tests.expect(ready.lexical_hash == (hash == 0 ? 1u : hash), "ready token reuses exact lexer hash");
        }
    }
    tests.expect(expected_tokens != 0 && word_offset == compact.size(),
        "ready stream covers every compact token exactly once");
#else
    if (!prepare_all_roots(tests, files, lexical, roots)) return;
#endif
    preprocessor_configuration configuration;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    parser_failure failure;
    std::vector<parser_warning> warnings;
    semantic_parse_telemetry telemetry;
    if (!tests.expect(succeeded(parse_semantic_project(files, lexical, roots.size(),
            configuration, strings, identities, G, sources, &failure, &warnings,
            &telemetry, true)), "parse multiple bounded construction windows")) return;
#if defined(CW_HEADER_SOURCE_OVERLAP_V2) && (defined(CW_SOURCE_PREHASH_PARALLEL_V2) || defined(CW_SOURCE_PREDECODE_PARALLEL_V2) || defined(CW_SOURCE_MODEL_V2))
    tests.expect(telemetry.source_overlap_prepared == 1,
        "Source preparation actually joins the worker started before Header semantics");
#ifdef CW_SOURCE_MODEL_DIRECT_V2
    tests.expect(telemetry.source_model_direct_assignments >= 260,
        "overlapped syntax operations feed direct Source validation without token replay");
#endif
#endif
#ifdef CW_SOURCE_LEXER_TOKENS_V2
    tests.expect(telemetry.source_lexer_token_count == expected_tokens &&
            lexical.source_tokens(roots[1]).empty(),
        "Source consumes ready lexer tokens and releases them after semantic construction");
#endif
#ifdef CW_HEADER_LEXER_TOKENS_V2
    tests.expect(telemetry.header_v2_lexer_token_count != 0,
        "Header physical lexer publishes ready tokens into contextual replay");
#endif
#ifdef CW_HEADER_TOKEN_ONLY_V2
    tests.expect(telemetry.header_v2_lexer_token_count != 0 &&
            telemetry.header_v2_compact_word_count == 0,
        "PUBLISH Header pipeline consumes ready tokens with zero compact word storage");
#endif
#ifdef CW_SOURCE_TOKEN_ONLY_V2
    tests.expect(telemetry.source_compact_word_count == 0 &&
        telemetry.source_ready_cursor_token_count == telemetry.source_token_count,
        "token-only Source never stores or reads compact words");
#endif
#if !defined(CW_SOURCE_PREHASH_PARALLEL_V2) && !defined(CW_SOURCE_PREDECODE_PARALLEL_V2) && !defined(CW_SOURCE_MODEL_V2)
    tests.expect(telemetry.source_ready_cursor_token_count == 0 &&
            telemetry.source_compact_cursor_token_count == telemetry.source_token_count &&
            telemetry.source_compact_word_count != 0,
        "compact configuration actually reads words directly without ready arrays");
#endif
    const auto type = G.find_type(identities.find(identities.root(), strings.find("T"), identity_kind::type));
    const auto object_a = identities.find(identities.root(), strings.find("a"), identity_kind::object);
    const auto member = G.find_member(type, strings.find("value"));
    object_initialization_record value;
    tests.expect(G.object_count() == 4 && G.link_count() == 1 && G.initialization_count() == 4 &&
            G.initialization({object_a, endpoint_ref{member}}, value) && value.value.bits() == 130,
        "window boundaries preserve last-write-wins, strings, declarations and namespace commits");
    tests.expect(warnings.size() == 259 &&
            warnings.back().file == roots[1] && warnings.back().source.offset == text.rfind("value"),
        "window commits retain every warning in original source order");
}

// HEADER-SEMANTIC-SPACE-01 test
void test_header_semantic_space(test_state& tests) {
    tests.expect(
        classify_header_scope_symbol(token_kind::kw_struct, false) ==
            header_scope_symbol::record_declaration &&
        classify_header_scope_symbol(token_kind::kw_class, false) ==
            header_scope_symbol::record_declaration &&
        classify_header_scope_symbol(token_kind::kw_union, false) ==
            header_scope_symbol::record_declaration,
        "Header semantic space classifies record declarations");

    tests.expect(
        classify_header_scope_symbol(token_kind::kw_int, true) ==
            header_scope_symbol::object_declaration &&
        classify_header_scope_symbol(token_kind::kw_const, true) ==
            header_scope_symbol::object_declaration &&
        classify_header_scope_symbol(token_kind::identifier, true) ==
            header_scope_symbol::object_declaration,
        "Header semantic space collapses object declaration starts");

    tests.expect(
        header_scope_transition(
            false,
            header_scope_symbol::end_of_stream) ==
            header_scope_action::finish_root &&
        header_scope_transition(
            true,
            header_scope_symbol::end_of_stream) ==
            header_scope_action::fail_unclosed_scope &&
        header_scope_transition(
            true,
            header_scope_symbol::close_scope) ==
            header_scope_action::close_scope &&
        header_scope_transition(
            false,
            header_scope_symbol::close_scope) ==
            header_scope_action::reject,
        "Header semantic space preserves scope boundary semantics");
}

// PUBLISH reuse must preserve root-local provenance and macro/scope behavior.
void test_header_v2_context_reuse(test_state& tests) {
    const auto execute = [&](const std::vector<std::filesystem::path>& paths,
        std::size_t type_count, std::uint64_t definitions,
        std::size_t contribution_count, bool success = true) {
        file_context files;
        lexical_generation lexical;
        std::vector<file_id> roots;
        for (const auto& path : paths) {
            file_id id;
            if (!tests.expect(succeeded(files.resolve(path, file_kind::header, id)),
                    "reuse resolve roots")) return;
            roots.push_back(id);
        }
        if (!prepare_all_roots(tests, files, lexical, roots)) return;
        string_table strings;
        identity_space identities{strings};
        graph G;
        source_map sources;
        preprocessor_configuration configuration;
        parser_failure failure;
        semantic_parse_telemetry telemetry;
        const auto status = parse_semantic_project(files, lexical, roots.size(),
            configuration, strings, identities, G, sources, &failure,
            nullptr, &telemetry, true);
        if (!tests.expect(succeeded(status) == success,
                "reuse preserves success and failure")) {
            std::cerr << "reuse failure: " << failure.detail << '\n';
            return;
        }
        if (!success) return;
        (void)tests.expect(G.type_count() == type_count,
            "reuse preserves unique Graph types");
        (void)tests.expect(telemetry.header_v2_definitions == definitions,
            "reuse skips only eligible semantic definitions");
        (void)tests.expect(sources.finalized() &&
            sources.contribution_entries().size() == contribution_count,
            "reuse retains every root's ordered provenance");
        const auto shared_name = strings.find("ReuseShared");
        if (shared_name && roots.size() == 3) {
#ifdef CW_HEADER_MODEL_EFFECTIVE_V2
            (void)tests.expect(telemetry.header_v2_effective_records == 3,
                "physical Header model scans shared closure once across roots");
#endif
            const auto shared = identities.find(identities.root(), shared_name,
                identity_kind::type);
            for (std::size_t i = 0; i < roots.size(); ++i) {
                const auto contributions = sources.root(roots[i]);
                const auto dependencies = sources.root_dependencies(roots[i]);
                (void)tests.expect(!contributions.empty() &&
                    contributions[0].file == roots[2] &&
                    contributions[0].data == source_data_ref::type(shared, true),
                    "reuse retains include-site contribution order and owner");
                (void)tests.expect(i == 2 ? dependencies.empty() :
                    dependencies.size() == 1 &&
                    dependencies[0] == source_dependency_ref::type(shared),
                    "reuse retains root-local semantic dependencies");
            }
        }
    };
    const auto include = [](const temporary_source& file) {
        return "#include \"" + file.path().filename().string() + "\"\n";
    };
    {
        const temporary_source shared{"reuse_conditional",
            "#pragma once\n#ifdef UNUSED\n#undef UNUSED\n#endif\n"
            "struct ReuseShared { int value; };\n"};
        const temporary_source a{"reuse_a", "#pragma once\n" + include(shared) +
            "struct ReuseA { ReuseShared value; };\n"};
        const temporary_source b{"reuse_b", "#pragma once\n" + include(shared) +
            "struct ReuseB { ReuseShared value; };\n"};
        // Common, A and B are defined once, including a standalone Common root.
        execute({a.path(), b.path(), shared.path()}, 3, 3, 5);
    }
    {
        const temporary_source shared{"reuse_macro_branch",
            "#pragma once\n#ifdef SWITCH\nstruct ReuseAlternate { int x; };\n"
            "#else\nstruct ReuseCommon { int x; };\n#endif\n"};
        const temporary_source a{"reuse_macro_a", "#pragma once\n" + include(shared)};
        const temporary_source b{"reuse_macro_b", "#define SWITCH\n" + include(shared)};
        execute({a.path(), b.path()}, 2, 2, 2);
    }
    {
        // Replayed sibling subtrees share a once-only leaf. Each root must
        // retain the leaf contribution once, including after another root
        // has already populated all three cache entries.
        const temporary_source leaf{"reuse_diamond_leaf",
            "#pragma once\nstruct ReuseDiamondLeaf {};\n"};
        const temporary_source left{"reuse_diamond_left",
            "#pragma once\n" + include(leaf) +
            "struct ReuseDiamondLeft {};\n"};
        const temporary_source right{"reuse_diamond_right",
            "#pragma once\n" + include(leaf) +
            "struct ReuseDiamondRight {};\n"};
        const auto children = include(left) + include(right) + include(left);
        const temporary_source a{"reuse_diamond_a",
            "#pragma once\n" + children + "struct ReuseDiamondA {};\n"};
        const temporary_source b{"reuse_diamond_b",
            "#pragma once\n" + children + "struct ReuseDiamondB {};\n"};
        execute({a.path(), b.path(), leaf.path()}, 5, 5, 9);
    }
    {
        const temporary_source shared{"reuse_scoped", "#pragma once\nstruct ReuseScoped {};\n"};
        const temporary_source scope{"reuse_namespace", "namespace N {\n" + include(shared) + "}\n"};
        execute({shared.path(), scope.path()}, 2, 2, 2);
    }
    {
        const temporary_source shared{"reuse_active_write",
            "#pragma once\n#define LOCAL\n#undef LOCAL\nstruct ReuseWrite {};\n"};
        const temporary_source a{"reuse_write_a", "#pragma once\n" + include(shared)};
        const temporary_source b{"reuse_write_b", "#pragma once\n" + include(shared)};
        execute({a.path(), b.path()}, 1, 2, 2);
    }
    {
        const temporary_source shared{"reuse_no_once", "struct ReuseNoOnce {};\n"};
        const temporary_source a{"reuse_no_once_a", "#pragma once\n" + include(shared)};
        const temporary_source b{"reuse_no_once_b", "#pragma once\n" + include(shared)};
        execute({a.path(), b.path()}, 1, 2, 2);
    }
    {
        const temporary_source shared{"reuse_missing",
            "#pragma once\n#ifdef MISSING\n#include \"not-a-real-reuse-header.hpp\"\n"
            "#endif\nstruct ReuseMissing {};\n"};
        const temporary_source a{"reuse_missing_a", "#pragma once\n" + include(shared)};
        const temporary_source b{"reuse_missing_b", "#define MISSING\n" + include(shared)};
        execute({a.path(), b.path()}, 0, 0, 0, false);
    }
    {
        // A previously cached shallow subtree must not bypass the include
        // depth limit when reached through a much deeper second root.
        std::vector<std::unique_ptr<temporary_source>> chain;
        chain.push_back(std::make_unique<temporary_source>("reuse_depth_leaf",
            "#pragma once\nstruct ReuseDepth {};\n"));
        for (std::size_t i = 0; i < 270; ++i) {
            chain.push_back(std::make_unique<temporary_source>(
                "reuse_depth", "#pragma once\n" + include(*chain.back())));
        }
        execute({chain[20]->path(), chain.back()->path()}, 0, 0, 0, false);
    }
    {
        const temporary_source shared{"reuse_self", ""};
        {
            std::ofstream file{shared.path(), std::ios::binary | std::ios::trunc};
            file << "#pragma once\n" << include(shared) << "struct ReuseSelf {};\n";
        }
        const temporary_source a{"reuse_self_a", "#pragma once\n" + include(shared)};
        const temporary_source b{"reuse_self_b", "#pragma once\n" + include(shared)};
        execute({a.path(), b.path(), shared.path()}, 1, 1, 3);
    }
}

void test_parser_provenance(test_state &tests) {
    const temporary_source common{"common_provenance", "struct Shared { int field; };"};
    const auto include = "#include \"" + common.path().filename().string() + "\"\n";
    const temporary_source first{"first_provenance", include};
    const temporary_source second{"second_provenance", include};
    file_context files;
    lexical_generation lexical;
    file_id a, b;
    if (!prepare_root(tests, first.path(), files, lexical, a) ||
        !prepare_root(tests, second.path(), files, lexical, b))
        return;
    lexical_stream stream;
    if (!tests.expect(succeeded(lexer::tokenize(a, files.content(a), stream)) &&
                          succeeded(lexical.publish(a, 0, stream)),
                      "restore first root tokens"))
        return;
    string_table strings;
    identity_space identities{strings};
    graph G;
    source_map sources;
    preprocessor_configuration configuration;
    parser_failure failure;
    tests.expect(succeeded(parse_semantic_project(
                     files, lexical, 2, configuration, strings, identities, G, sources, &failure)),
                 "parse shared discovered include");
    tests.expect(files.size() == 3 && sources.finalized() && sources.file_entries().size() == 3 &&
                     sources.contribution_entries().size() == 2 &&
                     sources.file_index_entries().size() == 2 &&
                     sources.root(file_id{1}).size() == 1 &&
                     sources.root(file_id{2}).size() == 1 &&
                     sources.contribution_entries()[0].file == file_id{3} &&
                     sources.contribution_entries()[1].file == file_id{3} &&
                     sources.type_presence_entries()[0] == source_type_presence{2, 2},
                 "parser preserves root-owned provenance for a shared physical include");
    const auto rejected = [&](std::string_view initial, std::string_view conflict,
                              std::size_t expected_contributions) {
        const temporary_source child{"conflict_provenance", conflict};
        const auto text =
            std::string{initial} + "\n#include \"" + child.path().filename().string() + "\"\n";
        const temporary_source root{"conflicting_root", text};
        file_context inputs;
        lexical_generation tokens;
        file_id id;
        if (!prepare_root(tests, root.path(), inputs, tokens, id))
            return;
        string_table atoms;
        identity_space names{atoms};
        graph candidate;
        source_map provenance;
        parser_failure error;
        tests.expect(
            !succeeded(parse_semantic_project(
                inputs, tokens, 1, configuration, atoms, names, candidate, provenance, &error)),
            "reject semantic conflict");
        bool only_root = true;
        for (const auto &entry : provenance.contribution_entries())
            only_root = only_root && entry.file == id;
        tests.expect(!provenance.finalized() &&
                         provenance.contribution_entries().size() == expected_contributions && only_root,
                     "failed G operation adds no child provenance");
    };
    rejected("struct T { int a; };", "struct T { double a; };", 1);
    rejected("static int value;", "static double value;", 1);
}
// HEADER-V2-OPT-08-VALIDATE: adversarial exact-ID oracle, using real V2 APIs.
// An independent old merge orders ALL local candidates before interning;
// this must agree with OPT08 for every exact string_id and spelling.
static std::uint32_t opt08_validation_hash(std::string_view value) noexcept {
    std::uint32_t h = 2166136261u;
    for (unsigned char c : value) {
        h ^= c;
        h *= 16777619u;
    }
    return h == 0 ? 1u : h;
}

static void test_opt08_validate_canonical(test_state& tests) {
    constexpr std::string_view collision_a = "symbol_2358134358169914857";
    constexpr std::string_view collision_b = "symbol_10434063315635585752";
    tests.expect(collision_a != collision_b &&
                 opt08_validation_hash(collision_a) == opt08_validation_hash(collision_b),
                 "OPT08 actual 32-bit FNV-1a collision fixture");

    // Four configurations: empty and prepopulated global dictionaries,
    // with varied physical file counts and collision placement.
    for (std::uint32_t scenario = 0; scenario < 4; ++scenario) {
        const std::size_t count = scenario == 0 ? 1u : scenario == 1 ? 2u :
                                  scenario == 2 ? 5u : 7u;
        std::vector<std::string> bytes(count);
        std::vector<std::vector<std::string>> names(count);
        std::vector<std::vector<std::uint32_t>> offsets(count);
        std::vector<std::unique_ptr<lexical_symbol_stream_v2>> streams;
        streams.reserve(count);
        std::vector<lexical_symbol_source_v2> inputs;
        inputs.reserve(count);

        for (std::size_t file = 0; file < count; ++file) {
            auto& items = names[file];
            items.push_back(std::string{collision_a});
            items.push_back(std::string{collision_b});
            // Duplicate names within and across physical files; include
            // colliding items again to stress exact-equality probing.
            for (std::uint32_t i = 0; i < 384; ++i) {
                auto name = std::string{"identifier_"} +
                    std::to_string((i * 23u + static_cast<std::uint32_t>(file) * 11u) % 271u);
                items.push_back(std::move(name));
                if ((i % 7u) == 0u) items.push_back(items.back());
            }
            items.push_back(std::string{collision_b});
            items.push_back(std::string{collision_a});

            auto& data = bytes[file];
            for (const auto& name : items) {
                offsets[file].push_back(static_cast<std::uint32_t>(data.size()));
                data += name;
                data += ' ';
            }
        }

        for (std::size_t file = 0; file < count; ++file) {
            auto stream = std::make_unique<lexical_symbol_stream_v2>();
            const auto id = file_id{static_cast<std::uint32_t>(3 + file * 17)};
            bool ok = succeeded(stream->reset(id, bytes[file].size()));
            if (!tests.expect(ok, "OPT08 initialize local symbols")) return;
            for (std::size_t i = 0; i < names[file].size(); ++i) {
                const auto& name = names[file][i];
                ok = succeeded(stream->record_identifier(
                    bytes[file], opt08_validation_hash(name), offsets[file][i],
                    static_cast<std::uint32_t>(name.size())));
                if (!tests.expect(ok, "OPT08 append real local symbol")) return;
            }
            inputs.push_back({stream.get(), bytes[file]});
            streams.push_back(std::move(stream));
        }

        string_table original, candidate;
        // Prepopulate with a deliberately different insertion order, including
        // one colliding spelling while the other remains initially absent.
        std::vector<std::string> seed;
        if (scenario != 0) {
            seed.push_back("unrelated_prepop");
            seed.push_back(std::string{collision_a});
            for (std::uint32_t i = 0; i < 200; ++i)
                seed.push_back(std::string{"identifier_"} + std::to_string((i * 37u) % 271u));
        }
        if (scenario == 3) seed.push_back(std::string{collision_b});
        for (const auto& name : seed) {
            string_id left, right;
            if (!tests.expect(succeeded(original.intern(name, left)) &&
                              succeeded(candidate.intern(name, right)) && left == right,
                              "OPT08 seed global string_table")) return;
        }

        struct reference_candidate {
            std::uint32_t hash, length, source, local;
            std::string_view spelling;
        };
        std::vector<reference_candidate> all;
        for (std::size_t f = 0; f < count; ++f) {
            auto records = streams[f]->symbols();
            for (std::size_t n = 0; n < records.size(); ++n) {
                auto& item = records[n];
                all.push_back({item.hash, item.source_length,
                               static_cast<std::uint32_t>(f),
                               static_cast<std::uint32_t>(n + 1),
                               streams[f]->spelling(local_symbol_id_v2{
                                    static_cast<std::uint32_t>(n+1)}, bytes[f])});
            }
        }
        std::sort(all.begin(), all.end(), [&](const auto& a, const auto& b) {
            if (a.hash != b.hash) return a.hash < b.hash;
            if (a.length != b.length) return a.length < b.length;
            if (a.spelling != b.spelling) return a.spelling < b.spelling;
            const auto af = streams[a.source]->file().value();
            const auto bf = streams[b.source]->file().value();
            return af != bf ? af < bf : a.local < b.local;
        });

        std::vector<std::vector<string_id>> old_ids(count);
        for (std::size_t f = 0; f < count; ++f)
            old_ids[f].resize(streams[f]->symbol_count());
        std::string_view previous;
        std::uint32_t previous_hash = 0;
        bool have_previous = false;
        string_id global;
        for (const auto& c : all) {
            if (!have_previous || c.hash != previous_hash || c.spelling != previous) {
                if (!tests.expect(succeeded(original.intern(c.spelling, global)) && global,
                                  "OPT08 original all-sort intern oracle")) return;
                previous = c.spelling;
                previous_hash = c.hash;
                have_previous = true;
            }
            old_ids[c.source][c.local - 1] = global;
        }
        std::vector<lexical_symbol_resolution_v2> actual;
        if (!tests.expect(succeeded(merge_lexical_symbols_v2(inputs, candidate, actual)) &&
                          actual.size() == count,
                          "OPT08 native multi-file optimized merge")) return;
        for (std::size_t f = 0; f < count; ++f) {
            for (std::size_t j = 0; j < old_ids[f].size(); ++j) {
                const auto obtained = actual[f].resolve(
                    local_symbol_id_v2{static_cast<std::uint32_t>(j+1)});
                if (!tests.expect(obtained == old_ids[f][j],
                                  "OPT08 exact local-to-global ID parity")) return;
            }
        }
        if (!tests.expect(original.size() == candidate.size(),
                          "OPT08 canonical table size parity")) return;
        for (std::size_t id = 1; id <= original.size(); ++id) {
            const auto lhs = original.spelling(static_cast<std::uint32_t>(id));
            const auto rhs = candidate.spelling(static_cast<std::uint32_t>(id));
            if (!tests.expect(lhs == rhs, "OPT08 exact global ID ordering")) return;
        }
    }
}
}
#include "header_v2_semantic_contract_cases.hpp"
}

int main(int argc, char** argv) {
#ifdef CW_SOURCE_TOKEN_BINDING_AB
    if(const auto* reuse=std::getenv("CW_SOURCE_TOKEN_BINDING_REUSE"))
        cw::server::detail::source_token_binding_reuse=std::string_view{reuse} != "0";
#endif
    if (argc == 3 && std::string_view{argv[1]} == "--header-support-matrix")
        return cw::server::run_header_support_matrix(std::filesystem::absolute(argv[2]));
#ifdef CW_PUBLISH_NO_SHA256_AB
    const auto* hash_reference=std::getenv("CW_PUBLISH_SHA256_REFERENCE");
    cw::server::detail::publish_hash_reference=hash_reference&&std::string_view{hash_reference}=="1";
#endif
#ifdef CW_HEADER_STATE_LAZY_AB
    const auto* eager = std::getenv("CW_HEADER_STATE_EAGER");
    cw::server::detail::header_record_state_eager = eager && std::string_view{eager} == "1";
#endif
    using namespace cw::server;

    try {
        test_state tests;

#ifdef CW_HEADER_TOKEN_ONLY_V2
        test_header_token_only_32(tests);
#endif
        test_semantic_cursor_v2_decode_09(tests);
        test_semantic_cursor_v2_identifier_contract(tests);

        test_lexical_symbols_v2(
            tests);

        test_lexical_symbols_v2_growth_04(tests);
        test_publish_physical_01(tests);
        test_owned_verified_content(tests);
        test_stable_snapshot_proofs(tests);
        test_opt08_validate_canonical(tests); // HEADER-V2-OPT-08-VALIDATE

        test_prepared_include_v2(
            tests);

        test_macro_fastpath_08(tests);
        test_header_v2_semantic14_macro_transition(tests); // HEADER-V2-SEMANTIC-14

        test_include_positive_resolution_reuse_12(tests);
        test_include_form_search_order_12(tests);

        test_prepared_include_anchor_replay_11(tests);

        test_preprocessor_v2_include_execution(
            tests);

        test_header_v2_pragma_once_29(tests);
        test_header_v2_semantic_once_01(tests);

        test_graph_resolved_v2(
            tests);

        test_header_parser_v2_parity_01(
            tests);

        test_header_parser_v2_parity_02(
            tests);

        test_header_multi_base_01(
            tests);

        test_header_v2_differential_01(tests);

        test_header_v2_differential_02(tests);
        test_header_v2_semantic_contract(tests);

        test_header_parser_v2_minimal(
            tests);

        test_header_source_semantic_split(
            tests);

        test_header_semantic_space(tests);
        test_source_v2_assignment_dispatch(tests);
        test_source_array_reference_indices(tests);
        test_source_pointer_addresses(tests);
        test_source_base_reference_bindings(tests);
        test_source_v2_cross_root_endpoints(tests);
        test_source_v2_owned_endpoint_paths(tests);
        test_source_v2_construction_window(tests);

        test_sparse_semantic_replay_order(
            tests);

        test_source_preprocessor_rejected(
            tests);

        test_header_streaming_order(
            tests);

        test_header_static_constructor_binding(
            tests);
        test_header_literals_static(tests);
    test_header_templates(tests);
    test_source_template_instantiation(tests);
    test_duplicate_alias_warning(tests);
    test_scalar_type_names(tests);

        test_record_scratch_isolation(tests);
        test_nested_constructor_defaults(tests);
        test_header_v2_aggregate_member_defaults(tests);
        test_header_v2_relative_aggregate_references(tests);
        test_constructor_relative_order_links(tests);
        test_header_v2_record_index_attribute(tests);
        test_inherited_constructor_defaults(tests);
        test_constructor_array_defaults(tests);
        test_constructor_aggregate_defaults(tests);

        test_class_abi_semantics(
            tests);

        test_source_bit_initialization(tests);
        test_source_string_assignment(tests);
        test_packed_source_char_overwrites(tests);
        test_source_string_scratch_lifetime(tests);
        test_source_value_initialization(
            tests);

        test_flat_source_cursor(tests);
        test_source_value_initialization_last_wins(
            tests);

        test_source_link_semantic_dependencies(
            tests);

        test_source_link_failure_provenance(
            tests);

        test_declarator_arrays(
            tests);

        test_invalid_array_declarators(
            tests);

        test_subobject_link_endpoints(
            tests);

        test_subobject_link_diagnostics(
            tests);

        test_semantic_type_diagnostics(
            tests);

        test_header_v2_context_reuse(tests);
        test_parser_provenance(tests);

        test_header_name_diagnostics(
            tests);

        test_conversion_operators(tests);
        test_assignment_operators(tests);
        test_compound_assignment_operators(tests);
        test_logical_not_operator(tests);
        test_comparison_operators(tests);
        test_global_include_directories(tests);
        test_subscript_operators(tests);
        test_microsoft_int64(tests);
        test_enum_v4(tests);

        test_conditional_entry_floor(
            tests);

        test_pragma_once_and_angled_includes(tests);
        test_parallel_include_preparation(tests);
        test_self_include_guard(
            tests);

        test_parser_scope_limit(
            tests);

        if (tests.failures != 0) {
            std::cerr
                << tests.failures
                << " frontend regression test(s) failed\n";
            return 1;
        }

        std::cout
            << "frontend regression tests passed\n";

        return 0;
    }
    catch (const std::exception& error) {
        std::cerr
            << "UNEXPECTED EXCEPTION: "
            << error.what()
            << '\n';
        return 1;
    }
    catch (...) {
        std::cerr
            << "UNEXPECTED NON-STANDARD EXCEPTION\n";
        return 1;
    }
}
