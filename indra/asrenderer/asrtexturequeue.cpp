/**
 * @file asrtexturequeue.cpp
 * asrtexturequeue.cpp
 * See asrtexturequeue.h.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#include "asrtexturequeue.h"
#include "asratmosphere.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace asr
{

uint32_t textureDecodeMask(const TextureDesc& desc)
{
    if (!desc.color || desc.swizzle == TextureSwizzle::AlphaOnly)
    {
        return 0;
    }
    if (desc.swizzle == TextureSwizzle::Luminance || desc.swizzle == TextureSwizzle::LuminanceAlpha)
    {
        return 1u; // the luminance, in R; LuminanceAlpha's alpha (G) stays plain
    }
    switch (desc.format)
    {
        case TextureFormat::R8:
        case TextureFormat::RG8:
        case TextureFormat::BC4:
        case TextureFormat::BC5:
            return 0; // one or two channels that are not luminance: data
        default:
            return 7u;
    }
}

uint32_t textureBytesPerPixel(TextureFormat format)
{
    return format == TextureFormat::R8 ? 1 : format == TextureFormat::RG8 ? 2 : 4;
}

uint64_t textureMipOffset(const TextureDesc& desc, uint32_t level, bool blocks)
{
    uint64_t total = 0;
    uint64_t width = desc.width;
    uint64_t height = desc.height;
    for (uint32_t i = 0; i < level; ++i)
    {
        total += blocks ? ((width + 3) / 4) * ((height + 3) / 4) * textureBlockBytes(desc.format)
                        : width * height * textureBytesPerPixel(desc.format);
        width = std::max<uint64_t>(width / 2, 1);
        height = std::max<uint64_t>(height / 2, 1);
    }
    return total;
}

uint64_t textureBytes(const TextureDesc& desc)
{
    return textureMipOffset(desc, desc.mipLevels, textureCompressed(desc.format));
}

TextureFormat chooseTextureFormat(const uint8_t* pixels, uint32_t width, uint32_t height, uint32_t channels)
{
    const TextureFormat plain = channels == 1 ? TextureFormat::R8 : channels == 2 ? TextureFormat::RG8 : TextureFormat::RGBA8;
    constexpr uint32_t SMALLEST = 8;
    // Whole blocks only: Metal asks it of a compressed texture's size.
    if (!pixels || width < SMALLEST || height < SMALLEST || width % 4 != 0 || height % 4 != 0 || channels == 0 || channels > 4)
    {
        return plain;
    }
    if (channels == 1)
    {
        return TextureFormat::BC4;
    }
    if (channels == 2)
    {
        return TextureFormat::BC5;
    }
    if (channels == 4)
    {
        const size_t count = size_t(width) * height;
        for (size_t i = 0; i < count; ++i)
        {
            if (pixels[i * 4 + 3] != 255)
            {
                return TextureFormat::BC7;
            }
        }
    }

    // Opaque colour. BC1 bands where a block changes a little and smoothly: its endpoints
    // have 5 or 6 bits and it has four steps, so a gentle gradient (skin, sky) shows
    // stairs. A block is smooth when its largest channel range is above 0 and at most
    // SMOOTH_RANGE. Up to SAMPLES blocks spread over the image are looked at.
    constexpr uint32_t SMOOTH_RANGE = 24;
    constexpr uint32_t SAMPLES = 1024;
    constexpr uint32_t SMOOTH_PERCENT = 20;
    const uint32_t blocksX = width / 4;
    const uint32_t blocksY = height / 4;
    const uint64_t blocks = uint64_t(blocksX) * blocksY;
    const uint64_t stride = std::max<uint64_t>(blocks / SAMPLES, 1);
    uint32_t sampled = 0;
    uint32_t smooth = 0;
    for (uint64_t block = 0; block < blocks; block += stride)
    {
        const uint32_t bx = uint32_t(block % blocksX) * 4;
        const uint32_t by = uint32_t(block / blocksX) * 4;
        uint8_t lo[3] = { 255, 255, 255 };
        uint8_t hi[3] = { 0, 0, 0 };
        for (uint32_t y = 0; y < 4; ++y)
        {
            const uint8_t* row = pixels + (size_t(by + y) * width + bx) * channels;
            for (uint32_t x = 0; x < 4; ++x)
            {
                for (uint32_t c = 0; c < 3; ++c)
                {
                    lo[c] = std::min(lo[c], row[x * channels + c]);
                    hi[c] = std::max(hi[c], row[x * channels + c]);
                }
            }
        }
        const uint32_t range = std::max({ hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2] });
        smooth += range > 0 && range <= SMOOTH_RANGE ? 1 : 0;
        ++sampled;
    }
    return smooth * 100 >= sampled * SMOOTH_PERCENT ? TextureFormat::BC7 : TextureFormat::BC1;
}

TextureQueue::TextureQueue(MemoryBudget* budget) : mBudget(budget)
{
    // Its pixel waits here until the device gives the ring.
    const uint32_t white = create(TextureDesc());
    const uint8_t pixel[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
    std::lock_guard<std::mutex> producer(mProducer);
    Waiting fill;
    fill.command.type = TextureCommand::Type::Upload;
    fill.command.slot = white;
    fill.command.width = 1;
    fill.command.height = 1;
    fill.pieces.emplace_back(new uint8_t[4]);
    memcpy(fill.pieces[0].get(), pixel, 4);
    fill.rowBytes = 4;
    mWaitingBytes += 4;
    mWaiting.push_back(std::move(fill));
}

uint32_t TextureQueue::createEncoded(const TextureDesc& desc)
{
    return create(desc, 0, 0, true);
}

void TextureQueue::replaceEncoded(uint32_t slot, const TextureDesc& desc)
{
    replace(slot, desc, 0, true);
}

void TextureQueue::uploadBlocks(uint32_t slot, const TextureDesc& desc, uint32_t level, const void* blocks)
{
    // A row is a row of blocks: four rows of texels.
    const uint32_t width = std::max(desc.width >> level, 1u);
    const uint32_t height = std::max(desc.height >> level, 1u);
    const uint32_t rows = (height + 3) / 4;
    const uint64_t rowBytes = uint64_t((width + 3) / 4) * textureBlockBytes(desc.format);
    upload(slot, level, 0, 0, width, rows, blocks, size_t(rowBytes * rows));
}

void TextureQueue::takeEncoded(std::vector<EncodedTexture>& encoded)
{
    std::lock_guard<std::mutex> lock(mMutex);
    for (EncodedTexture& texture : mEncoded)
    {
        encoded.push_back(std::move(texture));
    }
    mEncoded.clear();
}

void TextureQueue::addEncoded(EncodedTexture&& encoded)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mEncoded.push_back(std::move(encoded));
}

uint32_t TextureQueue::create(const TextureDesc& desc, uint32_t sourceSlot, uint32_t sourceMip, bool encoded)
{
    TextureCommand command;
    command.type = TextureCommand::Type::Create;
    command.desc = desc;
    command.sourceSlot = sourceSlot;
    command.sourceMip = sourceMip;
    command.encoded = encoded;

    std::lock_guard<std::mutex> producer(mProducer);
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mFreeSlots.empty())
        {
            command.slot = mFreeSlots.back();
            mFreeSlots.pop_back();
        }
        else if (mNextSlot < WATER_WHITECAP_SLOT) // the last three slots are the water's wave spectrum, focus and whitecaps (asratmosphere.h)
        {
            command.slot = mNextSlot++;
        }
        else
        {
            return 0;
        }
    }
    if (mBudget)
    {
        mBudget->reserveAnyway(MemoryCategory::Textures, textureBytes(desc));
    }
    const uint32_t slot = command.slot;
    queue(std::move(command));
    return slot;
}

void TextureQueue::replace(uint32_t slot, const TextureDesc& desc, uint32_t fromMip, bool encoded)
{
    if (slot == 0)
    {
        return;
    }
    TextureCommand command;
    command.type = TextureCommand::Type::Create;
    command.slot = slot;
    command.replace = true;
    command.encoded = encoded;
    command.desc = desc;
    command.sourceSlot = fromMip != 0 ? slot : 0;
    command.sourceMip = fromMip;

    std::lock_guard<std::mutex> producer(mProducer);
    if (mBudget)
    {
        mBudget->reserveAnyway(MemoryCategory::Textures, textureBytes(desc));
    }
    queue(std::move(command));
}

void TextureQueue::publish(uint32_t slot)
{
    if (slot == 0)
    {
        return;
    }
    TextureCommand command;
    command.type = TextureCommand::Type::Publish;
    command.slot = slot;

    std::lock_guard<std::mutex> producer(mProducer);
    queue(std::move(command));
}

void TextureQueue::queue(TextureCommand&& command)
{
    if (!mWaiting.empty())
    {
        Waiting behind;
        behind.command = std::move(command);
        mWaiting.push_back(std::move(behind));
        return;
    }
    std::lock_guard<std::mutex> lock(mMutex);
    mCommands.push_back(std::move(command));
}

bool TextureQueue::reserve(uint64_t bytes, uint64_t& position)
{
    if (!mRing || bytes > mRingSize)
    {
        return false;
    }
    // A piece never wraps: one that would is moved to the start, and the gap goes
    // back with it.
    uint64_t start = mRingHead;
    const uint64_t offset = start % mRingSize;
    if (offset + bytes > mRingSize)
    {
        start += mRingSize - offset;
    }
    const uint64_t end = (start + bytes + UPLOAD_RING_ALIGNMENT - 1) / UPLOAD_RING_ALIGNMENT * UPLOAD_RING_ALIGNMENT;
    if (end - mRingTail.load(std::memory_order_acquire) > mRingSize)
    {
        return false;
    }
    position = start;
    mRingHead = end;
    return true;
}

void TextureQueue::sendPieces(const TextureCommand& upload, uint32_t rowBytes, uint32_t firstRow, uint32_t rows, uint64_t position)
{
    const uint32_t rowsPerPiece = uint32_t(std::max<uint64_t>(mPieceBytes / rowBytes, 1));
    std::lock_guard<std::mutex> lock(mMutex);
    for (uint32_t done = 0; done < rows;)
    {
        const uint32_t count = std::min(rowsPerPiece, rows - done);
        TextureCommand piece = upload;
        piece.y = upload.y + firstRow + done;
        piece.height = count;
        piece.ringOffset = position % mRingSize + uint64_t(done) * rowBytes;
        piece.ringBytes = uint64_t(count) * rowBytes;
        piece.ringEnd = position + uint64_t(done + count) * rowBytes;
        mCommands.push_back(piece);
        done += count;
    }
}

bool TextureQueue::writeRows(Waiting& upload)
{
    const uint32_t height = upload.command.height;
    while (upload.rowsDone < height)
    {
        const uint32_t rows = std::min(upload.pieceRows, height - upload.rowsDone);
        const uint64_t bytes = uint64_t(rows) * upload.rowBytes;
        uint64_t position = 0;
        if (!reserve(bytes, position))
        {
            return false;
        }
        std::unique_ptr<uint8_t[]>& piece = upload.pieces[upload.rowsDone / upload.pieceRows];
        if (piece)
        {
            memcpy(mRing + position % mRingSize, piece.get(), bytes);
            piece.reset(); // in the ring now: its staging goes at once
        }
        else
        {
            memset(mRing + position % mRingSize, 0, bytes); // rows the producer never wrote
        }
        sendPieces(upload.command, upload.rowBytes, upload.rowsDone, rows, position);
        upload.rowsDone += rows;
        mWaitingBytes -= bytes;
    }
    return true;
}

void TextureQueue::sendWaiting()
{
    while (!mWaiting.empty())
    {
        Waiting& front = mWaiting.front();
        if (front.command.type == TextureCommand::Type::Upload)
        {
            if (!writeRows(front))
            {
                return;
            }
        }
        else
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mCommands.push_back(std::move(front.command));
        }
        mWaiting.pop_front();
    }
}

bool TextureQueue::beginUpload(uint32_t slot, uint32_t level, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                               uint32_t rowBytes)
{
    mProducer.lock(); // until finishUpload()
    mOpen = Waiting();
    mOpen.command.type = TextureCommand::Type::Upload;
    mOpen.command.slot = slot;
    mOpen.command.level = level;
    mOpen.command.x = x;
    mOpen.command.y = y;
    mOpen.command.width = width;
    mOpen.command.height = height;
    mOpen.rowBytes = rowBytes;
    mOpenInRing = false;
    if (slot == 0 || height == 0 || rowBytes == 0)
    {
        mOpen.command.slot = 0;
        return false;
    }

    // Straight into the ring when nothing waits before it and it fits in one run.
    const uint64_t bytes = uint64_t(rowBytes) * height;
    if (mWaiting.empty() && reserve(bytes, mOpenPosition))
    {
        mOpenInRing = true;
        return true;
    }
    // Else staged in the pieces the ring will take it in, made as rows are written.
    mOpen.pieceRows = uint32_t(std::max<uint64_t>(mPieceBytes / rowBytes, 1));
    mOpen.pieces.resize((height + mOpen.pieceRows - 1) / mOpen.pieceRows);
    return true;
}

uint8_t* TextureQueue::uploadRow(uint32_t row)
{
    if (mOpen.command.slot == 0 || row >= mOpen.command.height)
    {
        return nullptr;
    }
    if (mOpenInRing)
    {
        return mRing + mOpenPosition % mRingSize + uint64_t(row) * mOpen.rowBytes; // one run: no wrap inside
    }
    const uint32_t index = row / mOpen.pieceRows;
    std::unique_ptr<uint8_t[]>& piece = mOpen.pieces[index];
    if (!piece)
    {
        const uint32_t rows = std::min(mOpen.pieceRows, mOpen.command.height - index * mOpen.pieceRows);
        piece.reset(new uint8_t[size_t(rows) * mOpen.rowBytes]);
    }
    return piece.get() + size_t(row - index * mOpen.pieceRows) * mOpen.rowBytes;
}

void TextureQueue::finishUpload()
{
    if (mOpen.command.slot != 0)
    {
        if (mOpenInRing)
        {
            sendPieces(mOpen.command, mOpen.rowBytes, 0, mOpen.command.height, mOpenPosition);
        }
        else
        {
            mWaitingBytes += uint64_t(mOpen.rowBytes) * mOpen.command.height;
            mWaiting.push_back(std::move(mOpen));
            sendWaiting();
        }
    }
    mOpen = Waiting();
    mProducer.unlock();
}

uint32_t TextureQueue::freeSlots()
{
    std::lock_guard<std::mutex> lock(mMutex);
    return WATER_WHITECAP_SLOT - mNextSlot + uint32_t(mFreeSlots.size());
}

void TextureQueue::upload(uint32_t slot, uint32_t level, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                          const void* pixels, size_t bytes)
{
    const uint32_t rowBytes = height != 0 ? uint32_t(bytes / height) : 0;
    if (beginUpload(slot, level, x, y, width, height, rowBytes))
    {
        for (uint32_t row = 0; row < height; ++row)
        {
            memcpy(uploadRow(row), static_cast<const uint8_t*>(pixels) + size_t(row) * rowBytes, rowBytes);
        }
    }
    finishUpload();
}

void TextureQueue::generateMips(uint32_t slot, uint64_t readBack)
{
    if (slot == 0)
    {
        return;
    }
    TextureCommand command;
    command.type = TextureCommand::Type::GenerateMips;
    command.slot = slot;
    command.readBack = readBack;

    std::lock_guard<std::mutex> producer(mProducer);
    queue(std::move(command));
}

void TextureQueue::destroy(uint32_t slot, uint64_t lastList)
{
    if (slot == 0)
    {
        return;
    }
    TextureCommand command;
    command.type = TextureCommand::Type::Destroy;
    command.slot = slot;
    command.lastList = lastList;

    std::lock_guard<std::mutex> producer(mProducer);
    queue(std::move(command));
}

void TextureQueue::flush()
{
    std::lock_guard<std::mutex> producer(mProducer);
    sendWaiting();
}

void TextureQueue::setUploadRing(uint8_t* memory, uint64_t bytes, uint64_t pieceBytes)
{
    std::lock_guard<std::mutex> producer(mProducer);
    mRing = memory;
    mRingSize = bytes / UPLOAD_RING_ALIGNMENT * UPLOAD_RING_ALIGNMENT;
    mPieceBytes = std::min(pieceBytes, mRingSize);
    sendWaiting();
}

void TextureQueue::take(std::vector<TextureCommand>& commands)
{
    std::lock_guard<std::mutex> lock(mMutex);
    commands.insert(commands.end(), mCommands.begin(), mCommands.end());
    mCommands.clear();
}

void TextureQueue::releaseRing(uint64_t ringEnd)
{
    uint64_t tail = mRingTail.load(std::memory_order_relaxed);
    while (ringEnd > tail && !mRingTail.compare_exchange_weak(tail, ringEnd, std::memory_order_release, std::memory_order_relaxed))
    {
    }
}

void TextureQueue::releaseSlot(uint32_t slot)
{
    std::lock_guard<std::mutex> lock(mMutex);
    mFreeSlots.push_back(slot);
}

} // namespace asr
