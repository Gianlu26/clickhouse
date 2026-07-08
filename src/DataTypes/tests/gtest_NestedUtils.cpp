#include <DataTypes/NestedUtils.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeNested.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypeNullable.h>
#include <Core/Block.h>
#include <gtest/gtest.h>

using namespace DB;

GTEST_TEST(NestedUtils, collect)
{
    DataTypePtr uint_type = std::make_shared<DataTypeUInt32>();
    DataTypePtr array_type = std::make_shared<DataTypeArray>(std::make_shared<DataTypeUInt32>());

    const NamesAndTypesList source_columns =
    {
        {"id", uint_type},
        {"arr1", array_type},
        {"b.id", uint_type},
        {"b.arr1", array_type},
        {"b.arr2", array_type}
    };

    auto nested_type = createNested({uint_type, uint_type}, {"arr1", "arr2"});
    const NamesAndTypesList columns_with_subcolumns =
    {
        {"id", uint_type},
        {"arr1", array_type},
        {"b.id", uint_type},
        {"b", "arr1", nested_type, array_type},
        {"b", "arr2", nested_type, array_type}
    };

    const NamesAndTypesList columns_with_nested =
    {
        {"id", uint_type},
        {"arr1", array_type},
        {"b.id", uint_type},
        {"b", nested_type},
    };

    ASSERT_EQ(Nested::convertToSubcolumns(source_columns).toString(), columns_with_subcolumns.toString());
    ASSERT_EQ(Nested::collect(source_columns).toString(), columns_with_nested.toString());
}

/// Extracting a flattened subcolumn from a Nullable(Tuple(...)) parent must produce a schema-driven
/// RESULT TYPE, independent of the current null map contents. In particular, an EMPTY sample block
/// (no rows, so no nulls) is used for schema planning (e.g. StorageHive::read); the flattened
/// subcolumn type must match a data block that carries nulls. The type also follows the extracted
/// subcolumn nullable policy (`allow_nullable_tuple_in_extracted_subcolumns`): scalar leaves are
/// always Nullable, but a Tuple-valued element stays plain `Tuple(...)` when the setting is off (the
/// gtest has no global context, so the setting reads as its default off). Regression for PR #109741
/// (bot review on the #109726/#101272 fix).
GTEST_TEST(NestedUtils, extractSubcolumnFromNullableTuplePreservesTypeOnEmptyBlock)
{
    DataTypePtr uint_type = std::make_shared<DataTypeUInt32>();
    DataTypePtr string_type = std::make_shared<DataTypeString>();

    /// Nullable(Tuple(a Tuple(x UInt32, y String), b String))
    DataTypePtr inner_tuple = std::make_shared<DataTypeTuple>(
        DataTypes{uint_type, string_type}, Strings{"x", "y"});
    DataTypePtr outer_tuple = std::make_shared<DataTypeTuple>(
        DataTypes{inner_tuple, string_type}, Strings{"a", "b"});
    DataTypePtr nullable_tuple = std::make_shared<DataTypeNullable>(outer_tuple);

    /// Empty block (0 rows) — the schema-planning / sample-block case.
    Block block;
    block.insert({nullable_tuple->createColumn(), nullable_tuple, "t"});

    NestedColumnExtractHelper extractor(block, /*case_insentive_=*/false);

    /// The Tuple-valued element t.a must stay plain Tuple(...) with the setting off, but the parent
    /// null must be pushed down so its scalar leaves are Nullable (direct-subcolumn semantics).
    auto col_a = extractor.extractColumn("t.a");
    ASSERT_TRUE(col_a.has_value());
    ASSERT_EQ(col_a->type->getName(), "Tuple(x Nullable(UInt32), y Nullable(String))");

    /// Deep flattened scalar leaf t.a.x must be Nullable(UInt32), not UInt32.
    auto col_ax = extractor.extractColumn("t.a.x");
    ASSERT_TRUE(col_ax.has_value());
    ASSERT_EQ(col_ax->type->getName(), "Nullable(UInt32)");

    /// Sibling leaf t.a.y must be Nullable(String).
    auto col_ay = extractor.extractColumn("t.a.y");
    ASSERT_TRUE(col_ay.has_value());
    ASSERT_EQ(col_ay->type->getName(), "Nullable(String)");

    /// Top-level scalar leaf t.b must be Nullable(String).
    auto col_b = extractor.extractColumn("t.b");
    ASSERT_TRUE(col_b.has_value());
    ASSERT_EQ(col_b->type->getName(), "Nullable(String)");
}
