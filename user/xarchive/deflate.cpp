#include "deflate.h"

#include <stdlib.h>
#include <string.h>

static const size_t XA_BLOCK_SIZE = 65535;
static const size_t XA_CODED_SIZE = XA_BLOCK_SIZE + (XA_BLOCK_SIZE + 7) / 8 + 128;
static const size_t XA_IO_SIZE = 8192;

struct XaBitWriter
{
    uint8_t *data;
    size_t capacity, size;
    uint32_t bits;
    unsigned bit_count;
    bool failed;
};

struct XaBitReader
{
    XaReadFn read;
    void *context;
    uint8_t data[XA_IO_SIZE];
    size_t position, size;
    uint64_t remaining, consumed, bits;
    unsigned bit_count;
    bool failed;
};

struct XaOutput
{
    XaWriteFn write;
    void *context;
    uint8_t data[XA_IO_SIZE];
    size_t size;
    uint64_t total;
    bool failed;
};

struct XaStreamWriter
{
    XaOutput output;
    uint32_t bits;
    unsigned bit_count;
};

struct XaHuffman
{
    uint16_t symbols[288];
    uint16_t counts[16];
    uint16_t first_code[16];
    uint16_t first_symbol[16];
    uint8_t max_length;
};

struct XaCompressState
{
    uint8_t input[XA_BLOCK_SIZE];
    uint8_t encoded[XA_CODED_SIZE];
    int32_t head[65536];
    int32_t previous[32768];
    XaStreamWriter writer;
};

struct XaInflateState
{
    XaBitReader reader;
    XaOutput output;
    uint8_t history[32768];
};

static bool output_flush(XaOutput *output)
{
    if (output->failed) return false;
    if (!output->size) return true;
    if (output->total > ~0ULL - output->size ||
        output->write(output->context, output->data, output->size) != 0)
    {
        output->failed = true;
        return false;
    }
    output->total += output->size;
    output->size = 0;
    return true;
}

static bool output_bytes(XaOutput *output, const void *data, size_t size)
{
    const uint8_t *source = (const uint8_t *)data;
    while (size && !output->failed)
    {
        size_t amount = sizeof(output->data) - output->size;
        if (amount > size) amount = size;
        memcpy(output->data + output->size, source, amount);
        output->size += amount;
        source += amount;
        size -= amount;
        if (output->size == sizeof(output->data) && !output_flush(output)) return false;
    }
    return !output->failed;
}

static void stream_bits(XaStreamWriter *writer, uint32_t value, unsigned count)
{
    writer->bits |= (value & ((1U << count) - 1U)) << writer->bit_count;
    writer->bit_count += count;
    while (writer->bit_count >= 8)
    {
        uint8_t byte = (uint8_t)writer->bits;
        output_bytes(&writer->output, &byte, 1);
        writer->bits >>= 8;
        writer->bit_count -= 8;
    }
}

static void stream_align(XaStreamWriter *writer)
{
    if (writer->bit_count) stream_bits(writer, 0, 8 - writer->bit_count);
}

static const uint16_t g_length_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t g_length_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t g_distance_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
    6145, 8193, 12289, 16385, 24577};
static const uint8_t g_distance_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static uint16_t reverse_bits(uint16_t value, unsigned count)
{
    uint16_t reversed = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        reversed = (uint16_t)((reversed << 1) | (value & 1U));
        value >>= 1;
    }
    return reversed;
}

static void writer_bits(XaBitWriter *writer, uint32_t value, unsigned count)
{
    if (writer->failed || count > 24)
    {
        writer->failed = true;
        return;
    }
    writer->bits |= (value & ((1U << count) - 1U)) << writer->bit_count;
    writer->bit_count += count;
    while (writer->bit_count >= 8)
    {
        if (writer->size >= writer->capacity)
        {
            writer->failed = true;
            return;
        }
        writer->data[writer->size++] = (uint8_t)writer->bits;
        writer->bits >>= 8;
        writer->bit_count -= 8;
    }
}

static void write_fixed_symbol(XaBitWriter *writer, unsigned symbol)
{
    uint16_t code;
    unsigned length;
    if (symbol <= 143)
    {
        code = (uint16_t)(0x30 + symbol);
        length = 8;
    }
    else if (symbol <= 255)
    {
        code = (uint16_t)(0x190 + symbol - 144);
        length = 9;
    }
    else if (symbol <= 279)
    {
        code = (uint16_t)(symbol - 256);
        length = 7;
    }
    else
    {
        code = (uint16_t)(0xc0 + symbol - 280);
        length = 8;
    }
    writer_bits(writer, reverse_bits(code, length), length);
}

static unsigned hash3(const uint8_t *input)
{
    return (unsigned)(((input[0] * 251U) ^ (input[1] * 31U) ^ input[2]) & 0xffffU);
}

static void write_match(XaBitWriter *writer, size_t length, size_t distance)
{
    unsigned length_code = 0;
    for (; length_code < 28 && length >= g_length_base[length_code + 1]; ++length_code) {}
    write_fixed_symbol(writer, 257 + length_code);
    writer_bits(writer, (uint32_t)(length - g_length_base[length_code]), g_length_extra[length_code]);

    unsigned distance_code = 0;
    for (; distance_code < 29 && distance >= g_distance_base[distance_code + 1]; ++distance_code) {}
    writer_bits(writer, reverse_bits((uint16_t)distance_code, 5), 5);
    writer_bits(writer, (uint32_t)(distance - g_distance_base[distance_code]), g_distance_extra[distance_code]);
}

// Each block has a fresh match dictionary. Blocks share a bit stream rather
// than concatenating independently padded Deflate streams. The 32 KiB match
// distance and all allocations stay bounded even beyond the 4 GiB boundary.
static bool compress_block(XaCompressState *state, size_t size)
{
    for (size_t i = 0; i < 65536; ++i) state->head[i] = -1;
    for (size_t i = 0; i < 32768; ++i) state->previous[i] = -1;
    XaBitWriter block = {state->encoded, sizeof(state->encoded), 0, 0, 0, false};
    writer_bits(&block, 2, 3); // Non-final fixed Huffman block.
    size_t position = 0;
    while (position < size && !block.failed)
    {
        size_t best_length = 0, best_distance = 0;
        if (position + 2 < size)
        {
            int32_t candidate = state->head[hash3(state->input + position)];
            unsigned searched = 0;
            size_t maximum = size - position;
            if (maximum > 258) maximum = 258;
            while (candidate >= 0 && searched++ < 48)
            {
                size_t prior = (size_t)candidate;
                if (prior >= position || position - prior > 32768) break;
                if (state->input[prior] == state->input[position] &&
                    state->input[prior + best_length] == state->input[position + best_length])
                {
                    size_t length = 0;
                    while (length < maximum && state->input[prior + length] == state->input[position + length])
                        ++length;
                    if (length >= 3 && length > best_length)
                    {
                        best_length = length;
                        best_distance = position - prior;
                        if (length == maximum) break;
                    }
                }
                candidate = state->previous[prior & 32767U];
            }
        }
        size_t consumed = best_length >= 3 ? best_length : 1;
        if (best_length >= 3) write_match(&block, best_length, best_distance);
        else write_fixed_symbol(&block, state->input[position]);
        for (size_t i = 0; i < consumed; ++i)
        {
            size_t current = position + i;
            if (current + 2 < size)
            {
                unsigned hash = hash3(state->input + current);
                state->previous[current & 32767U] = state->head[hash];
                state->head[hash] = (int32_t)current;
            }
        }
        position += consumed;
    }
    write_fixed_symbol(&block, 256);
    if (block.failed) return false;
    XaStreamWriter *writer = &state->writer;
    if (block.size + (block.bit_count + 7) / 8 >= size)
    {
        // Store incompressible blocks inside Deflate instead of growing them
        // by up to 12.5% or buffering/re-reading the complete source file.
        stream_bits(writer, 0, 3);
        stream_align(writer);
        stream_bits(writer, (uint32_t)size, 16);
        stream_bits(writer, (uint32_t)size ^ 0xffffU, 16);
        if (!output_bytes(&writer->output, state->input, size)) return false;
    }
    else
    {
        for (size_t i = 0; i < block.size && !writer->output.failed; ++i)
            stream_bits(writer, block.data[i], 8);
        stream_bits(writer, block.bits, block.bit_count);
    }
    return !writer->output.failed;
}

int xa_deflate_compress_stream(XaReadFn read, void *read_context, XaWriteFn write, void *write_context,
                              uint64_t *input_size, uint64_t *output_size)
{
    if (!read || !write || !input_size || !output_size) return -1;
    *input_size = *output_size = 0;
    XaCompressState *state = (XaCompressState *)calloc(1, sizeof(XaCompressState));
    if (state == NULL) return -1;
    state->writer.output.write = write;
    state->writer.output.context = write_context;
    bool ok = true, end = false;
    while (ok && !end)
    {
        size_t used = 0;
        while (used < sizeof(state->input))
        {
            size_t capacity = sizeof(state->input) - used;
            ssize_t got = read(read_context, state->input + used, capacity);
            if (got < 0 || (uint64_t)got > capacity) { ok = false; break; }
            if (!got) { end = true; break; }
            used += (size_t)got;
        }
        if (!ok) break;
        if (*input_size > ~0ULL - used) { ok = false; break; }
        *input_size += used;
        if (used) ok = compress_block(state, used);
    }
    if (ok)
    {
        // A final empty fixed block closes even an empty input stream.
        stream_bits(&state->writer, 3, 3);
        stream_bits(&state->writer, 0, 7); // Fixed-Huffman end-of-block symbol 256.
        stream_align(&state->writer);
        ok = output_flush(&state->writer.output);
    }
    *output_size = state->writer.output.total;
    free(state);
    return ok ? 0 : -1;
}

static uint32_t reader_bits(XaBitReader *reader, unsigned count)
{
    if (reader->failed || count > 24) { reader->failed = true; return 0; }
    while (reader->bit_count < count)
    {
        if (reader->position == reader->size)
        {
            size_t amount = reader->remaining > sizeof(reader->data) ? sizeof(reader->data) : (size_t)reader->remaining;
            if (!amount) { reader->failed = true; return 0; }
            ssize_t got = reader->read(reader->context, reader->data, amount);
            if (got <= 0 || (uint64_t)got > amount) { reader->failed = true; return 0; }
            reader->remaining -= (uint64_t)got;
            reader->position = 0;
            reader->size = (size_t)got;
        }
        reader->bits |= (uint64_t)reader->data[reader->position++] << reader->bit_count;
        ++reader->consumed;
        reader->bit_count += 8;
    }
    uint32_t result = (uint32_t)(reader->bits & (count ? (1U << count) - 1U : 0));
    reader->bits >>= count;
    reader->bit_count -= count;
    return result;
}

static void reader_align(XaBitReader *reader)
{
    unsigned discard = reader->bit_count & 7U;
    reader->bits >>= discard;
    reader->bit_count -= discard;
}

static bool build_huffman(XaHuffman *tree, const uint8_t *lengths, unsigned symbol_count)
{
    if (tree == NULL || lengths == NULL || symbol_count > 288) return false;
    memset(tree, 0, sizeof(*tree));
    for (unsigned symbol = 0; symbol < symbol_count; ++symbol)
    {
        if (lengths[symbol] > 15) return false;
        if (lengths[symbol] != 0)
        {
            tree->counts[lengths[symbol]]++;
            if (lengths[symbol] > tree->max_length) tree->max_length = lengths[symbol];
        }
    }
    if (tree->max_length == 0) return false;

    uint32_t code = 0;
    for (unsigned length = 1; length <= 15; ++length)
    {
        code = (code + tree->counts[length - 1]) << 1;
        if (code + tree->counts[length] > (1U << length)) return false;
        tree->first_code[length] = (uint16_t)code;
    }
    uint16_t next_symbol = 0;
    for (unsigned length = 1; length <= 15; ++length)
    {
        tree->first_symbol[length] = next_symbol;
        for (unsigned symbol = 0; symbol < symbol_count; ++symbol)
            if (lengths[symbol] == length) tree->symbols[next_symbol++] = (uint16_t)symbol;
    }
    return true;
}

static int read_symbol(XaBitReader *reader, const XaHuffman *tree)
{
    if (tree->max_length == 0)
    {
        reader->failed = true;
        return -1;
    }
    uint16_t code = 0;
    for (unsigned length = 1; length <= tree->max_length; ++length)
    {
        code = (uint16_t)(code | (reader_bits(reader, 1) << (length - 1)));
        if (reader->failed) return -1;
        uint16_t canonical = reverse_bits(code, length);
        if (canonical >= tree->first_code[length] && canonical - tree->first_code[length] < tree->counts[length])
        {
            uint16_t index = tree->first_symbol[length] + canonical - tree->first_code[length];
            return (int)tree->symbols[index];
        }
    }
    reader->failed = true;
    return -1;
}

static bool build_fixed_trees(XaHuffman *literal, XaHuffman *distance)
{
    uint8_t literal_lengths[288];
    uint8_t distance_lengths[32];
    for (unsigned i = 0; i <= 143; ++i) literal_lengths[i] = 8;
    for (unsigned i = 144; i <= 255; ++i) literal_lengths[i] = 9;
    for (unsigned i = 256; i <= 279; ++i) literal_lengths[i] = 7;
    for (unsigned i = 280; i <= 287; ++i) literal_lengths[i] = 8;
    memset(distance_lengths, 5, sizeof(distance_lengths));
    return build_huffman(literal, literal_lengths, 288) && build_huffman(distance, distance_lengths, 32);
}

static bool inflate_byte(XaInflateState *state, uint8_t byte, uint64_t *produced)
{
    state->history[*produced & 32767U] = byte;
    ++*produced;
    state->output.data[state->output.size++] = byte;
    return state->output.size != sizeof(state->output.data) || output_flush(&state->output);
}

static bool inflate_codes(XaInflateState *state, const XaHuffman *literal, const XaHuffman *distance,
                          uint64_t output_size, uint64_t *produced)
{
    XaBitReader *reader = &state->reader;
    while (!reader->failed)
    {
        int symbol = read_symbol(reader, literal);
        if (symbol < 0) return false;
        if (symbol < 256)
        {
            if (*produced >= output_size || !inflate_byte(state, (uint8_t)symbol, produced)) return false;
            continue;
        }
        if (symbol == 256) return true;
        if (symbol < 257 || symbol > 285) return false;
        unsigned length_index = (unsigned)symbol - 257;
        size_t length = g_length_base[length_index] + reader_bits(reader, g_length_extra[length_index]);
        int distance_symbol = read_symbol(reader, distance);
        if (distance_symbol < 0 || distance_symbol >= 30) return false;
        size_t back = g_distance_base[distance_symbol] + reader_bits(reader, g_distance_extra[distance_symbol]);
        if (reader->failed || back > *produced || length > output_size - *produced) return false;
        for (size_t i = 0; i < length; ++i)
            if (!inflate_byte(state, state->history[(*produced - back) & 32767U], produced)) return false;
    }
    return false;
}

int xa_deflate_decompress_stream(XaReadFn read, void *read_context, uint64_t input_size,
                                XaWriteFn write, void *write_context, uint64_t output_size)
{
    if (read == NULL || write == NULL) return -1;
    XaInflateState *state = (XaInflateState *)calloc(1, sizeof(XaInflateState));
    if (state == NULL) return -1;
    state->reader.read = read;
    state->reader.context = read_context;
    state->reader.remaining = input_size;
    state->output.write = write;
    state->output.context = write_context;
    XaBitReader *reader = &state->reader;
    XaOutput *output = &state->output;
    uint64_t produced = 0;
    int result = -1;
    bool final_block = false;
    while (!final_block && !reader->failed)
    {
        final_block = reader_bits(reader, 1) != 0;
        unsigned block_type = reader_bits(reader, 2);
        if (reader->failed || block_type == 3) goto done;
        if (block_type == 0)
        {
            reader_align(reader);
            unsigned length = reader_bits(reader, 16);
            unsigned inverse = reader_bits(reader, 16);
            if (reader->failed || (length ^ 0xffffU) != inverse || length > output_size - produced) goto done;
            for (unsigned i = 0; i < length; ++i)
            {
                if (!inflate_byte(state, (uint8_t)reader_bits(reader, 8), &produced)) goto done;
            }
            if (reader->failed) goto done;
            continue;
        }

        XaHuffman literal = {};
        XaHuffman distance = {};
        if (block_type == 1)
        {
            if (!build_fixed_trees(&literal, &distance)) goto done;
        }
        else
        {
            unsigned literal_count = reader_bits(reader, 5) + 257;
            unsigned distance_count = reader_bits(reader, 5) + 1;
            unsigned code_count = reader_bits(reader, 4) + 4;
            if (reader->failed || literal_count > 286 || distance_count > 32) goto done;
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            uint8_t code_lengths[19] = {};
            for (unsigned i = 0; i < code_count; ++i) code_lengths[order[i]] = (uint8_t)reader_bits(reader, 3);
            XaHuffman code_tree = {};
            if (reader->failed || !build_huffman(&code_tree, code_lengths, 19)) goto done;

            uint8_t lengths[318] = {};
            unsigned total = literal_count + distance_count;
            for (unsigned i = 0; i < total;)
            {
                int symbol = read_symbol(reader, &code_tree);
                if (symbol < 0) goto done;
                if (symbol <= 15)
                {
                    lengths[i++] = (uint8_t)symbol;
                    continue;
                }
                unsigned repeat;
                uint8_t value;
                if (symbol == 16)
                {
                    if (i == 0) goto done;
                    repeat = reader_bits(reader, 2) + 3;
                    value = lengths[i - 1];
                }
                else if (symbol == 17)
                {
                    repeat = reader_bits(reader, 3) + 3;
                    value = 0;
                }
                else if (symbol == 18)
                {
                    repeat = reader_bits(reader, 7) + 11;
                    value = 0;
                }
                else goto done;
                if (reader->failed || repeat > total - i) goto done;
                while (repeat--) lengths[i++] = value;
            }
            bool empty_distance_tree = true;
            for (unsigned i = 0; i < distance_count; ++i)
                if (lengths[literal_count + i] != 0) empty_distance_tree = false;
            if (lengths[256] == 0 || !build_huffman(&literal, lengths, literal_count) ||
                (!empty_distance_tree && !build_huffman(&distance, lengths + literal_count, distance_count))) goto done;
        }
        if (!inflate_codes(state, &literal, &distance, output_size, &produced)) goto done;
    }
    if (!reader->failed && produced == output_size && reader->consumed == input_size && output_flush(output))
        result = 0;
done:
    free(state);
    return result;
}
