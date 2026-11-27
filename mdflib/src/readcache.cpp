/*
 * Copyright 2024 Ingemar Hedvall
 * SPDX-License-Identifier: MIT
 */

#include "readcache.h"
#include <iostream>
#include <limits>

#include "mdf/mdflogstream.h"

namespace mdf::detail {

ReadCache::ReadCache( MdfBlock* block, std::streambuf& buffer)
: buffer_(buffer)
{
  data_list_ = dynamic_cast<DataListBlock*>(block);
  data_block_ = dynamic_cast<DataBlock*>(block);
  dg4_block_ = dynamic_cast<Dg4Block*>(block);

  if (dg4_block_ != nullptr) {
    const auto& cg_list = dg4_block_->Cg4();
    for (const auto& channel_group : cg_list) {
      if (!channel_group) {
        continue;
      }
      available_cg_list_.emplace(channel_group->RecordId(), channel_group.get());
      if (dg4_block_->IsSubscribingOnRecord(channel_group->RecordId())) {
        record_id_list_.insert(channel_group->RecordId());
      }
    }
  }

  if (data_list_ != nullptr) {
    max_data_count_ = data_list_->DataSize();
  } else if (data_block_ != nullptr) {
    max_data_count_ = data_block_->DataSize();
  }

  // Make a list of data blocks that simplify the stepping of data blocks.
  if (data_list_ != nullptr)  {
    data_list_->GetDataBlockList(block_list_);
  } else if (data_block_ != nullptr) {
    block_list_.push_back(data_block_);
  }
}

bool ReadCache::ParseRecord() {

  if (dg4_block_ == nullptr || dg4_block_->Cg4().empty() ) {
    return false;
  }
  if (data_count_ >= max_data_count_ || block_list_.empty()) {
    return false;
  }
  bool continue_reading = true;
  try {
    const auto record_id = ParseRecordId();
    const auto itr_group = available_cg_list_.size() == 1 ?
                available_cg_list_.begin() : available_cg_list_.find(record_id);
    const auto* channel_group = itr_group == available_cg_list_.cend() ?
               nullptr : itr_group->second;
    // const auto *channel_group = dg4_block_->FindCgRecordId(record_id);
    if (channel_group == nullptr) {
      throw std::runtime_error("No channel group found.");
    }
    if (channel_group->Flags() & CgFlag::VlsdChannel) {
      // This is normally used for the string,
      // and the CG block only includes one signal
      auto& temp = TakeRecord(4);
      GetArray(temp);
      const LittleBuffer<uint32_t> length(temp, 0);

      if (record_id_list_.find(record_id) == record_id_list_.cend()) {
        SkipBytes(length.value());
        const size_t sample = channel_group->Sample();
        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
      } else {
        auto& record = TakeRecord(length.value());
        GetArray(record);
        const size_t sample = channel_group->Sample();
        if (sample < channel_group->NofSamples()) {
          continue_reading = dg4_block_->NotifySampleObservers(sample,
                                  channel_group->RecordId(), record);
          channel_group->IncrementSample();
       }
      }

    } else {
      const size_t record_size = channel_group->NofDataBytes()
                                 + channel_group->NofInvalidBytes();
      // Normal fixed length records
      if (record_id_list_.find(record_id) == record_id_list_.cend()) {
        SkipBytes(record_size);
        const size_t sample = channel_group->Sample();
        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
      } else {
        auto& record = TakeRecord(record_size);
        GetArray(record);
        const size_t sample = channel_group->Sample();
        if (sample < channel_group->NofSamples()) {
          continue_reading = dg4_block_->NotifySampleObservers(sample,
                               channel_group->RecordId(), record);
          channel_group->IncrementSample();
        }
      }
    }
  } catch (const std::exception &err) {
    MDF_ERROR() << "Parse of record failed. Error: " << err.what();
    return false;
  } catch (...) {
    MDF_ERROR() << "Parse of record failed.";
    return false;
  }

  return continue_reading;
}

bool ReadCache::ParseRangeRecord(DgRange& range) {

  if (dg4_block_ == nullptr || dg4_block_->Cg4().empty() ) {
    return false;
  }
  if (data_count_ >= max_data_count_ || block_list_.empty()) {
    return false;
  }
  bool continue_reading = true;
  try {
    const auto record_id = ParseRecordId();
    auto *cg_range = range.GetCgRange(record_id);
    Cg4Block* channel_group = dg4_block_->FindCgRecordId(record_id);

    if (cg_range == nullptr || channel_group == nullptr) {
      throw std::runtime_error("No channel group range found.");
    }
    const size_t sample = channel_group->Sample(); // Previous sample index
    const size_t next_sample = sample + 1;

    if (channel_group->Flags() & CgFlag::VlsdChannel) {
      // This is normally used for string,
      // and the CG block only includes one signal
      auto& temp = TakeRecord(4);
      GetArray(temp);
      const LittleBuffer<uint32_t> length(temp, 0);
      if (!cg_range->IsUsed() ||
          next_sample < range.MinSample() ||
          next_sample > range.MaxSample() ) {
        // Skip this sample
        SkipBytes(length.value());
        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
        if (next_sample > range.MaxSample()) {
          // Mark this group as read
          cg_range->IsUsed(false);
        }
      } else if  (record_id_list_.find(record_id) == record_id_list_.cend()) {
        // This block should be covered by the above code.
        SkipBytes(length.value());
        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
      } else {
        auto& record = TakeRecord(length.value());
        GetArray(record);
        if (sample < channel_group->NofSamples()) {
          continue_reading = dg4_block_->NotifySampleObservers(sample,
                            record_id, record);
          channel_group->IncrementSample();
        }
      }
    } else {
      const size_t record_size = channel_group->NofDataBytes()
                                 + channel_group->NofInvalidBytes();
      // Normal fixed length records
      if (!cg_range->IsUsed() ||
          next_sample < range.MinSample() ||
          next_sample > range.MaxSample() ) {
        // Skip this sample
        SkipBytes(record_size);
        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
        if (next_sample > range.MaxSample()) {
          // Mark this group as read
          cg_range->IsUsed(false);
        }
      } else if (record_id_list_.find(record_id) == record_id_list_.cend()) {
        SkipBytes(record_size);

        if (sample < channel_group->NofSamples()) {
          channel_group->IncrementSample();
        }
      } else {
        auto& record = TakeRecord(record_size);
        GetArray(record);
        if (sample < channel_group->NofSamples()) {
          continue_reading = dg4_block_->NotifySampleObservers(sample,
                                            channel_group->RecordId(), record);
          channel_group->IncrementSample();
        }
      }
    }
  } catch (const std::exception &) {
    return false;
  }
  if (continue_reading) {
    continue_reading = !range.IsReady();
  }

  return continue_reading;
}

bool ReadCache::ParseSignalData() {
  if (data_count_ >= max_data_count_ || block_list_.empty()) {
    return false;
  }

  while (data_count_ < max_data_count_ ) {
    bool skip = false;
    try {

      std::vector<uint8_t> temp(4, 0);
      GetArray(temp);
      const LittleBuffer<uint32_t> length(temp, 0);

      if (!offset_filter_.empty() &&
           offset_filter_.find(offset_) == offset_filter_.cend()) {
        SkipBytes(length.value());
        skip = true;
        offset_ += 4 + length.value();
      } else {
        std::vector<uint8_t> raw_data(length.value());
        GetArray(raw_data);
        if (callback_) {
          callback_(offset_, raw_data);
        }
        offset_ += 4 + length.value();
      }
    } catch (const std::exception &) {
      return false;
    }
    if (!skip) {
      break;
    }
  }
  return data_count_ < max_data_count_;
}


bool ReadCache::ParseSignalDataOffset(uint64_t offset) {
  if (data_count_ >= max_data_count_ || block_list_.empty()) {
    return false;
  }
  if (offset < offset_) {
    MDF_ERROR() << "Invalid offset in call. Offset/Previous Offset: "
      << offset << "/" << offset_;
    return false;
  }

  if (uint64_t bytes_to_skip = offset - offset_; bytes_to_skip > 0 ) {
    SkipBytes(bytes_to_skip);
    offset_ += bytes_to_skip;
  }


  try {
    if (data_count_ + 4 > max_data_count_ ) {
      return false;
    }
    std::vector<uint8_t> temp(4, 0);
    GetArray(temp);
    const LittleBuffer<uint32_t> length(temp, 0);
    const uint32_t nof_bytes = length.value();

    if (data_count_ + nof_bytes > max_data_count_ ) {
      return false;
    }
    std::vector<uint8_t> raw_data(length.value());
    GetArray(raw_data);

    if (callback_) {
      callback_(offset_, raw_data);
    }
    offset_ += 4 + length.value();
  } catch (std::exception &err) {
    MDF_ERROR() << "Allocation error. Error: " << err.what();
    return false;
  }

  return data_count_ < max_data_count_;
}

bool ReadCache::ParseVlsdCgData() {

  if (dg4_block_ == nullptr || dg4_block_->Cg4().empty() ) {
    return false;
  }
  if (data_count_ >= max_data_count_ || block_list_.empty()) {
    return false;
  }

  while (data_count_ < max_data_count_ ) {
    bool skip = false;
    try {
      const auto record_id = ParseRecordId();
      const auto *channel_group = dg4_block_->FindCgRecordId(record_id);
      if (channel_group == nullptr) {
        throw std::runtime_error("No channel group found.");
      }
      if (channel_group->Flags() & CgFlag::VlsdChannel) {
        // This is normally used for string,
        // and the CG block only includes one signal
        std::vector<uint8_t> temp(4, 0);
        GetArray(temp);
        const LittleBuffer<uint32_t> length(temp, 0);

        if (record_id_list_.find(record_id) == record_id_list_.cend()) {
          SkipBytes(length.value());
          skip = true; // Do not return
        } else if (!offset_filter_.empty() &&
                   offset_filter_.find(offset_) == offset_filter_.cend()) {
          SkipBytes(length.value());
          offset_ += 4 + length.value();
          skip = true;
        } else {
          std::vector<uint8_t> raw_data(length.value());
          GetArray(raw_data);
          if (callback_) {
            callback_(offset_, raw_data);
          }
          offset_ += 4 + length.value();
        }
      } else {
        const size_t record_size = channel_group->NofDataBytes()
                                   + channel_group->NofInvalidBytes();
        SkipBytes(record_size);
        skip = true;
      }
    } catch (const std::exception &) {
      return false;
    }
    if (!skip) {
      break;
    }
  }

  return data_count_ <= max_data_count_;
}

bool ReadCache::GetNextByte(uint8_t &input) {
  if ( file_index_ < data_size_) {
    if (file_buffer_.empty()) {
      // Read direct from the file
     input = buffer_.sbumpc();
    } else {
      // Read from buffer in case of DZ block
      input = file_buffer_[file_index_];
    }
    ++file_index_;
    ++data_count_;
    return true;
  }

  if (block_index_ >= block_list_.size()) {
    return false;
  }

  auto* current_block = block_list_[block_index_];
  ++block_index_;
  if (current_block == nullptr) {
    return false;
  }
  file_index_ = 0;
  data_size_ = current_block->DataSize();
  if (current_block->BlockType() == "DZ") {
    // Need a temp buffer in between
    try {
      file_buffer_.resize(static_cast<size_t>(data_size_) );
    } catch (const std::exception&) {
       return false;
    }

    uint64_t temp_index = 0;
    current_block->CopyDataToBuffer(buffer_,file_buffer_, temp_index);
  } else {
    // Read from the file directly
    SetFilePosition(buffer_, current_block->DataPosition());
    file_buffer_.clear(); // Indicate that we read from the file directly
  }
    // Read in the data form file to
  if (file_index_ >= data_size_) {
    return false;
  }
  if (file_buffer_.empty()) {
    input = buffer_.sbumpc();
  } else {
    input = file_buffer_[file_index_];
  }
  ++file_index_;
  ++data_count_;
  return true;
}

uint64_t ReadCache::ParseRecordId() {
  if (dg4_block_ == nullptr) {
    throw std::runtime_error("Not a DG4 block");
  }

  switch (dg4_block_->RecordIdSize()) {
    case 0: {
      // Only one CG group
      const auto& cg_list = dg4_block_->Cg4();
      return cg_list.empty() ? 0 : cg_list[0]->RecordId();
    }

    case 1: {
      std::vector<uint8_t> temp(1);
      GetArray(temp);
      return temp[0];
    }

    case 2: {
      std::vector<uint8_t> temp(2,0);
      GetArray(temp);
      const LittleBuffer<uint16_t> record_id(temp,0);
      return record_id.value();
    }

    case 4: {
      std::vector<uint8_t> temp(4,0);
      GetArray(temp);
      const LittleBuffer<uint32_t> record_id(temp,0);
      return record_id.value();
    }

    case 8: {
      std::vector<uint8_t> temp(8,0);
      GetArray(temp);
      const LittleBuffer<uint64_t> record_id(temp,0);
      return record_id.value();
    }

    default:
      break;

  }
  throw std::runtime_error("Invalid record ID size.");
}


void ReadCache::GetArray(std::vector<uint8_t> &buffer) {
  const auto nof_bytes = buffer.size();
  if (file_index_ + nof_bytes <= data_size_) {
    if (file_buffer_.empty()) {
      const auto bytes = buffer_.sgetn(
          reinterpret_cast<char*>(buffer.data()),
          static_cast<std::streamsize>(nof_bytes));
      if (bytes != nof_bytes) {
        throw std::runtime_error("End of file detected.");
      }
    } else {
      std::copy_n(file_buffer_.cbegin() + static_cast<int>(file_index_),
                  nof_bytes,buffer.begin());
    }
    file_index_ += nof_bytes;
    data_count_ += nof_bytes;
    return;
  }
  for (auto& input : buffer) {
    if (!GetNextByte(input)){
      throw std::runtime_error("End of file detected.");
    }
  }
}

void ReadCache::SkipBytes(size_t nof_skip) {
  if (file_index_ + nof_skip <= data_size_) {
    if (file_buffer_.empty()) {
      const auto bytes = StepFilePosition(buffer_, nof_skip);
      if (bytes != nof_skip) {
        throw std::runtime_error("End of file detected.");
      }
    }
    file_index_ += nof_skip;
    data_count_ += nof_skip;
    return;
  }

  // First skip the remaining bytes.
  nof_skip -= data_size_ - file_index_;

  // If a list try to skip block by block first
  while (block_index_ < block_list_.size()) {
    file_index_ = 0;
    data_size_ = 0;
    auto* current_block = block_list_[block_index_];
    ++block_index_;
    if (current_block == nullptr) {
      break;
    }
    data_size_ = current_block->DataSize();
    if (nof_skip > data_size_) {
      nof_skip -= data_size_;
      continue;
    }
    // In right block. Set up the file buffer.
    if (current_block->BlockType() == "DZ") {
      try {
        file_buffer_.resize(static_cast<size_t>(data_size_) );
        uint64_t temp_index = 0;
        current_block->CopyDataToBuffer(buffer_,file_buffer_, temp_index);
      } catch (const std::exception&) {
        break;;
      }
    } else {
      file_buffer_.clear();
      SetFilePosition(buffer_, current_block->DataPosition());
    }
    break;
  }
  // Step to the byte inside
  if (nof_skip > 0) {
    if (file_buffer_.empty()) {
      const auto bytes = StepFilePosition(buffer_, nof_skip);
      if (bytes != nof_skip) {
        throw std::runtime_error("End of file detected.");
      }
    }
    file_index_ += nof_skip;
    data_count_ += nof_skip;
  }
}

bool ReadCache::SkipByte() {
  if ( file_index_ < data_size_) {
    if (file_buffer_.empty()) {
      const auto nof_bytes = StepFilePosition(buffer_, 1);
      if (nof_bytes != 1) {
        return false;
      }
    }
    ++file_index_;
    ++data_count_;
    return true;
  }

  file_index_ = 0;
  data_size_ = 0;
  if (block_index_ >= block_list_.size()) {
    return false;
  }

  auto* current_block = block_list_[block_index_];
  ++block_index_;
  if (current_block == nullptr) {
    return false;
  }
  data_size_ = current_block->DataSize();
  if (current_block->BlockType() == "DZ") {
    try {
      file_buffer_.resize(static_cast<size_t>(data_size_) );
      uint64_t temp_index = 0;
      current_block->CopyDataToBuffer(buffer_,file_buffer_, temp_index);
    } catch (const std::exception&) {
      return false;
    }
  } else {
    file_buffer_.clear();
    SetFilePosition(buffer_, current_block->DataPosition());
  }

  if (file_index_ >= data_size_) {
    return false;
  }
  if (file_buffer_.empty()) {
    const auto reads = StepFilePosition(buffer_, 1);
    if (reads != 1) {
      return false;
    }
  }
  ++file_index_;
  ++data_count_;
  return true;
}

void ReadCache::SetOffsetFilter(const std::vector<uint64_t> &offset_list) {
  offset_filter_.clear();
  for (const auto offset : offset_list ) {
    offset_filter_.insert(offset);
  }
}

void ReadCache::SetCallback(const std::function<void(uint64_t, const std::vector<uint8_t> &)> &callback) {
  callback_ = callback;
}

std::vector<uint8_t>& ReadCache::TakeRecord(size_t nbytes) {
  if (record_buffer_.size() != nbytes) {
    record_buffer_.resize(nbytes);
  }
  return record_buffer_;
}

void ReadCache::SkipSortedPrefix(const DgRange& range) {
  if (dg4_block_ == nullptr || dg4_block_->RecordIdSize() != 0) {
    return;
  }
  if (range.MinSample() <= 1) {
    return;
  }

  const Cg4Block* group = nullptr;
  size_t non_vlsd = 0;
  for (const auto& channel_group : dg4_block_->Cg4()) {
    if (!channel_group) {
      continue;
    }
    if ((channel_group->Flags() & CgFlag::VlsdChannel) != 0) {
      continue;
    }
    ++non_vlsd;
    group = channel_group.get();
  }
  if (non_vlsd != 1 || group == nullptr) {
    return;
  }
  if (!range.IsUsed(group->RecordId())) {
    return;
  }

  const uint64_t stride = static_cast<uint64_t>(group->NofDataBytes())
                           + static_cast<uint64_t>(group->NofInvalidBytes());
  if (stride == 0 || max_data_count_ < stride) {
    return;
  }

  uint64_t nskip = static_cast<uint64_t>(range.MinSample() - 1);
  const uint64_t max_records = max_data_count_ / stride;
  if (nskip > max_records) {
    nskip = max_records;
  }
  if (nskip > group->NofSamples()) {
    nskip = group->NofSamples();
  }
  if (nskip == 0) {
    return;
  }

  const uint64_t chunk_max = std::numeric_limits<size_t>::max() / stride;
  uint64_t left = nskip;
  while (left > 0) {
    uint64_t chunk = left;
    if (chunk > chunk_max) {
      chunk = chunk_max;
    }
    SkipBytes(static_cast<size_t>(chunk * stride));
    left -= chunk;
  }
  for (uint64_t sample = 0; sample < nskip; ++sample) {
    group->IncrementSample();
  }
}

const Cg4Block* ReadCache::SortedGroup(size_t& stride) const {
  stride = 0;
  if (dg4_block_ == nullptr || dg4_block_->RecordIdSize() != 0) {
    return nullptr;
  }

  const Cg4Block* group = nullptr;
  size_t non_vlsd = 0;
  for (const auto& channel_group : dg4_block_->Cg4()) {
    if (!channel_group) {
      continue;
    }
    if ((channel_group->Flags() & CgFlag::VlsdChannel) != 0) {
      continue;
    }
    ++non_vlsd;
    group = channel_group.get();
  }
  if (non_vlsd != 1 || group == nullptr) {
    return nullptr;
  }

  const uint64_t bytes = static_cast<uint64_t>(group->NofDataBytes())
                          + static_cast<uint64_t>(group->NofInvalidBytes());
  if (bytes == 0 || bytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
    return nullptr;
  }
  stride = static_cast<size_t>(bytes);
  return group;
}

bool ReadCache::CanWalkSorted() const {
  size_t stride = 0;
  const Cg4Block* group = SortedGroup(stride);
  if (group == nullptr) {
    return false;
  }
  return record_id_list_.find(group->RecordId()) != record_id_list_.cend();
}

bool ReadCache::LoadBlock() {
  while (file_index_ >= data_size_) {
    if (block_index_ >= block_list_.size()) {
      return false;
    }
    DataBlock* current_block = block_list_[block_index_];
    ++block_index_;
    if (current_block == nullptr) {
      return false;
    }
    file_index_ = 0;
    data_size_ = current_block->DataSize();
    if (data_size_ == 0) {
      continue;
    }
    if (current_block->BlockType() == "DZ") {
      file_buffer_.resize(static_cast<size_t>(data_size_));
      uint64_t temp_index = 0;
      current_block->CopyDataToBuffer(buffer_, file_buffer_, temp_index);
    } else {
      SetFilePosition(buffer_, current_block->DataPosition());
      file_buffer_.clear();
    }
    return true;
  }
  return true;
}

void ReadCache::WalkSorted(mdf::DgRange* range) {
  size_t stride = 0;
  const Cg4Block* group = SortedGroup(stride);
  if (group == nullptr || stride == 0) {
    return;
  }
  if (record_id_list_.find(group->RecordId()) == record_id_list_.cend()) {
    return;
  }

  const uint64_t record_id = group->RecordId();
  std::vector<uint8_t> carry;
  bool stop = false;

  auto deliver = [&](const uint8_t* rec) -> bool {
    const size_t sample = group->Sample();
    if (sample >= group->NofSamples()) {
      stop = true;
      return false;
    }
    if (range != nullptr) {
      CgRange* cg_range = range->GetCgRange(record_id);
      const size_t next_sample = sample + 1;
      if (cg_range == nullptr || !cg_range->IsUsed()
          || next_sample < range->MinSample()
          || next_sample > range->MaxSample()) {
        if (cg_range != nullptr && next_sample > range->MaxSample()) {
          cg_range->IsUsed(false);
          stop = true;
        }
        group->IncrementSample();
        if (stop || range->IsReady()) {
          stop = true;
          return false;
        }
        return true;
      }
    }
    const bool cont = dg4_block_->NotifySampleObservers(sample, record_id, rec, stride);
    group->IncrementSample();
    if (!cont || (range != nullptr && range->IsReady())) {
      stop = true;
      return false;
    }
    return true;
  };

  try {
    while (!stop && data_count_ < max_data_count_) {
      if (!LoadBlock()) {
        break;
      }
      uint64_t bytes_left = data_size_ - static_cast<uint64_t>(file_index_);
      const uint64_t room = max_data_count_ - data_count_;
      if (bytes_left > room) {
        bytes_left = room;
      }
      if (bytes_left == 0
          || bytes_left > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        break;
      }

      size_t available = static_cast<size_t>(bytes_left);
      // Uncompressed blocks are read in pieces. A one-sample probe must not
      // pull the rest of a large DT block into memory.
      if (file_buffer_.empty() && available > (1u << 20)) {
        size_t aligned = (1u << 20) - ((1u << 20) % stride);
        if (aligned < stride) {
          aligned = stride;
        }
        if (!carry.empty() && carry.size() < stride) {
          const size_t need = stride - carry.size();
          if (aligned < need) {
            aligned = need;
          }
        }
        if (available > aligned) {
          available = aligned;
        }
      }
      const uint8_t* base = nullptr;
      std::vector<uint8_t> direct;
      if (!file_buffer_.empty()) {
        if (file_index_ > file_buffer_.size()
            || available > file_buffer_.size() - file_index_) {
          break;
        }
        base = file_buffer_.data() + file_index_;
      } else {
        direct.resize(available);
        const auto got = buffer_.sgetn(reinterpret_cast<char*>(direct.data()),
                                        static_cast<std::streamsize>(available));
        if (got < 0 || static_cast<size_t>(got) != available) {
          break;
        }
        base = direct.data();
      }

      size_t offset = 0;
      if (!carry.empty()) {
        if (carry.size() >= stride) {
          break;
        }
        const size_t need = stride - carry.size();
        if (available < need) {
          carry.insert(carry.end(), base, base + available);
          offset = available;
        } else {
          carry.insert(carry.end(), base, base + need);
          offset = need;
          if (!deliver(carry.data())) {
            stop = true;
          }
          carry.clear();
        }
      }

      if (!stop) {
        const size_t rest = available - offset;
        const size_t nwhole = rest / stride;
        const uint8_t* rec = base + offset;
        for (size_t i = 0; i < nwhole; ++i) {
          if (!deliver(rec)) {
            stop = true;
            break;
          }
          rec += stride;
        }
        if (!stop) {
          const size_t tail = rest - nwhole * stride;
          if (tail > 0) {
            carry.assign(rec, rec + tail);
          }
        }
      }

      file_index_ += available;
      data_count_ += available;
    }
  } catch (const std::exception&) {
    return;
  }
}


} // Rnd namespace mdf::detail