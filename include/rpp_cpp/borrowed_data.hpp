#pragma once

#include <capnp/dynamic.h>
#include <capnp/message.h>
#include <kj/debug.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace rpp
{

// A byte range and the owner that keeps it valid across nested reads.
class DataConst
{
public:
  DataConst(capnp::Data::Reader reader, std::shared_ptr<const void> lifetime = nullptr)
  : bytes_(reader), lifetime_(std::move(lifetime)) {}

  std::size_t size() const {return bytes_.size();}
  bool empty() const {return size() == 0;}
  std::uint8_t operator[](std::size_t index) const {return bytes_[index];}
  const std::uint8_t * begin() const {return bytes_.begin();}
  const std::uint8_t * end() const {return bytes_.end();}
  operator capnp::Data::Reader() const {return bytes_;}

private:
  capnp::Data::Reader bytes_;
  std::shared_ptr<const void> lifetime_;
};

// Keep schema field indices distinct from list element indices.
enum class BorrowedFieldIndex : unsigned int {};

// Populate paths before handing the tree to a reader. Child views retain the
// same tree, so traversing an existing field or list element never allocates.
class BorrowedDataFields
{
public:
  template<typename First, typename ... Rest>
  void set(DataConst data, First first, Rest ... rest)
  {
    auto * field = &entry(first);
    ((field = &field->entry(rest)), ...);
    field->data_ = std::move(data);
  }

private:
  friend class BorrowedMessageBacking;

  void write(capnp::DynamicStruct::Builder builder) const
  {
    const auto schema_fields = builder.getSchema().getFields();
    for (const auto & [field_index, field] : fields_) {
      const auto index = static_cast<unsigned int>(field_index);
      KJ_REQUIRE(index < schema_fields.size(), "Borrowed data field index is out of bounds", index);
      const auto schema_field = schema_fields[index];
      if (field.data_) {
        builder.set(schema_field, static_cast<capnp::Data::Reader>(*field.data_));
      } else {
        field.write_child(builder.get(schema_field));
      }
    }
  }

  void write(capnp::DynamicList::Builder builder) const
  {
    for (const auto & [index, element] : elements_) {
      KJ_REQUIRE(index < builder.size(), "Borrowed data list index is out of bounds", index);
      const auto wire_index = static_cast<unsigned int>(index);
      if (element.data_) {
        builder.set(wire_index, static_cast<capnp::Data::Reader>(*element.data_));
      } else {
        element.write_child(builder[wire_index]);
      }
    }
  }

  BorrowedDataFields & entry(BorrowedFieldIndex field) {return fields_[field];}
  BorrowedDataFields & entry(std::size_t index) {return elements_[index];}

  void write_child(capnp::DynamicValue::Builder builder) const
  {
    if (builder.getType() == capnp::DynamicValue::LIST) {
      write(builder.as<capnp::DynamicList>());
    } else {
      write(builder.as<capnp::DynamicStruct>());
    }
  }

  std::optional<DataConst> data_;
  std::map<BorrowedFieldIndex, BorrowedDataFields> fields_;
  std::map<std::size_t, BorrowedDataFields> elements_;
  std::once_flag encode_once_;
  std::shared_ptr<void> encoded_message_;
};

class BorrowedMessageBacking
{
public:
  static std::shared_ptr<void> attach(
    std::shared_ptr<void> metadata, std::unique_ptr<BorrowedDataFields> fields)
  {
    if (!fields) {return metadata;}
    auto * root = fields.get();
    return std::shared_ptr<void>(
      root, BorrowedMessageBacking{std::move(metadata), std::move(fields)});
  }

  // The control block owns the metadata and the entire tree. Its stored
  // deleter identifies handles whose pointer selects a branch of that tree.
  void operator()(void *) noexcept
  {
    fields_.reset();
    metadata_.reset();
  }

  static std::shared_ptr<void> child(
    const std::shared_ptr<void> & parent, BorrowedFieldIndex field)
  {
    auto * fields = branch(parent);
    if (!fields) {return parent;}
    const auto found = fields->fields_.find(field);
    return std::shared_ptr<void>(
      parent, found == fields->fields_.end() ? nullptr : &found->second);
  }

  static std::shared_ptr<void> child(const std::shared_ptr<void> & parent, std::size_t index)
  {
    auto * fields = branch(parent);
    if (!fields) {return parent;}
    const auto found = fields->elements_.find(index);
    return std::shared_ptr<void>(
      parent, found == fields->elements_.end() ? nullptr : &found->second);
  }

  static DataConst data(
    capnp::Data::Reader reader, const std::shared_ptr<void> & parent, BorrowedFieldIndex field)
  {
    const auto * fields = branch(parent);
    if (fields) {
      const auto found = fields->fields_.find(field);
      if (found != fields->fields_.end() && found->second.data_) {
        return *found->second.data_;
      }
    }
    return DataConst(reader, parent);
  }

  template<typename Wire>
  static typename Wire::Reader wire_reader(
    typename Wire::Reader reader, const std::shared_ptr<void> & lifetime)
  {
    auto * fields = branch(lifetime);
    if (!fields) {return reader;}
    // The branch corresponds to one wire type and one reader. All shallow
    // copies share its encoded message, including concurrent conversions.
    std::call_once(fields->encode_once_, [fields, reader] {
        fields->encoded_message_ = std::make_shared<EncodedWire<Wire>>(reader, *fields);
    });
    return static_cast<const EncodedWire<Wire> *>(fields->encoded_message_.get())->reader;
  }

private:
  BorrowedMessageBacking(
    std::shared_ptr<void> metadata, std::unique_ptr<BorrowedDataFields> fields) noexcept
  : metadata_(std::move(metadata)), fields_(std::move(fields)) {}

  template<typename Wire>
  struct EncodedWire
  {
    EncodedWire(typename Wire::Reader source, const BorrowedDataFields & fields)
    {
      message.setRoot(source);
      auto root = message.getRoot<Wire>();
      fields.write(capnp::toDynamic(root));
      reader = root.asReader();
    }

    capnp::MallocMessageBuilder message;
    typename Wire::Reader reader;
  };

  static BorrowedDataFields * branch(const std::shared_ptr<void> & lifetime)
  {
    return std::get_deleter<BorrowedMessageBacking>(lifetime) ?
           static_cast<BorrowedDataFields *>(lifetime.get()) : nullptr;
  }

  std::shared_ptr<void> metadata_;
  std::unique_ptr<BorrowedDataFields> fields_;
};

}  // namespace rpp
