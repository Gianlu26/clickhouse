#include <DataTypes/NestedUtils.h>
#include <DataTypes/DataTypesNumber.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeNested.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypeNullable.h>
#include <Columns/ColumnNullable.h>
#include <Columns/ColumnTuple.h>
#include <Core/Block.h>
#include <Core/Field.h>
#include <Common/FieldVisitorToString.h>
#include <Common/assert_cast.h>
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
/// subcolumn nullable policy (`allow_nullable_tuple_in_extracted_subcolumns`, applied at the terminal
/// extraction point): with the setting off (the gtest has no global context, so it reads as its
/// default off) an extracted TUPLE element stays plain `Tuple(x UInt32, y String)` with default tuple
/// values on parent-NULL rows, while a directly extracted deeper SCALAR leaf like `t.a.x` is
/// `Nullable(UInt32)`. This matches the direct-subcolumn contract in
/// tests/queries/0_stateless/03917_tuple_inside_nullable_tuple_subcolumns.reference. Regression for
/// PR #109741 (bot review on the #109726/#101272 fix).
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

    /// Extracting the TUPLE element t.a stays plain Tuple(x UInt32, y String) with the setting off
    /// (default-row semantics on parent NULL), NOT nullable leaves.
    auto col_a = extractor.extractColumn("t.a");
    ASSERT_TRUE(col_a.has_value());
    ASSERT_EQ(col_a->type->getName(), "Tuple(x UInt32, y String)");

    /// Directly extracting the deeper SCALAR leaf t.a.x must be Nullable(UInt32), not UInt32.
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

/// Data-carrying counterpart: with the setting off, extracting the tuple element t.a from a
/// Nullable(Tuple(a Tuple(x UInt32, y String), b String)) block that has a NULL parent row must
/// return a plain Tuple(x UInt32, y String) whose NULL row holds the type defaults (0, '') — the
/// same default-row semantics as the direct-subcolumn contract in
/// tests/queries/0_stateless/03917_tuple_inside_nullable_tuple_subcolumns.reference. Guards against
/// the terminal Nullable-unwrap returning garbage instead of defaults at parent-NULL rows.
GTEST_TEST(NestedUtils, extractTupleElementFromNullableTupleWithNullRowGivesDefaults)
{
    DataTypePtr uint_type = std::make_shared<DataTypeUInt32>();
    DataTypePtr string_type = std::make_shared<DataTypeString>();

    DataTypePtr inner_tuple = std::make_shared<DataTypeTuple>(
        DataTypes{uint_type, string_type}, Strings{"x", "y"});
    DataTypePtr outer_tuple = std::make_shared<DataTypeTuple>(
        DataTypes{inner_tuple, string_type}, Strings{"a", "b"});
    DataTypePtr nullable_tuple = std::make_shared<DataTypeNullable>(outer_tuple);

    /// Two rows: (( (10,'aa'), 'B' )) and a NULL row whose nested payload is NON-default
    /// ((99,'zz'),'Z'). ColumnNullable does not guarantee the payload under a NULL row is the type
    /// default, so if the terminal unwrap merely dropped the null map (getNestedColumnPtr) it would
    /// surface (99,'zz') instead of (0,''). Inserting a real value BEFORE flagging the row null
    /// reproduces the Arrow/ORC/Hive case: without the default-materializing unwrap this row0/row1
    /// assertion fails.
    auto column = nullable_tuple->createColumn();
    column->insert(Tuple{Tuple{UInt64(10), String("aa")}, String("B")});
    column->insert(Tuple{Tuple{UInt64(99), String("zz")}, String("Z")});
    assert_cast<ColumnNullable &>(*column).getNullMapData()[1] = 1;

    Block block;
    block.insert({std::move(column), nullable_tuple, "t"});

    NestedColumnExtractHelper extractor(block, /*case_insentive_=*/false);

    auto col_a = extractor.extractColumn("t.a");
    ASSERT_TRUE(col_a.has_value());
    ASSERT_EQ(col_a->type->getName(), "Tuple(x UInt32, y String)");
    ASSERT_EQ(col_a->column->size(), 2u);

    Field row0;
    Field row1;
    col_a->column->get(0, row0);
    col_a->column->get(1, row1);
    ASSERT_EQ(applyVisitor(FieldVisitorToString(), row0), "(10, 'aa')");
    /// Parent-NULL row must be the tuple default, not garbage.
    ASSERT_EQ(applyVisitor(FieldVisitorToString(), row1), "(0, '')");
}
