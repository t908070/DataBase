
#ifndef LOG_OP_CC
#define LOG_OP_CC

#include "MyDB_LogicalOps.h"
#include "Aggregate.h"
#include "BPlusSelection.h"
#include "RegularSelection.h"
#include "ScanJoin.h"
#include "SortMergeJoin.h"
#include <algorithm>
#include <functional>
#include <iostream>
#include <set>

MyDB_TableReaderWriterPtr LogicalTableScan ::execute(
    map<string, MyDB_TableReaderWriterPtr> &allTableReaderWriters,
    map<string, MyDB_BPlusTreeReaderWriterPtr> &allBPlusReaderWriters) {

  // get the reader/writer for the underlying storage (by base table name)
  auto it = allTableReaderWriters.find(inputSpec->getName());
  if (it == allTableReaderWriters.end()) {
    cout << "Could not find table " << inputSpec->getName() << "\n";
    return nullptr;
  }

  // use the same buffer manager, but an aliased table object so the schema
  // matches predicates
  MyDB_BufferManagerPtr bufferMgr = it->second->getBufferMgr();
  MyDB_TableReaderWriterPtr input =
      make_shared<MyDB_TableReaderWriter>(inputSpec, bufferMgr);
  MyDB_TableReaderWriterPtr output =
      make_shared<MyDB_TableReaderWriter>(outputSpec, bufferMgr);

  // build the selection predicate
  string pred = "bool[true]";
  if (!selectionPred.empty()) {
    pred = selectionPred[0]->toString();
    for (size_t i = 1; i < selectionPred.size(); i++) {
      pred = "&& (" + pred + ", " + selectionPred[i]->toString() + ")";
    }
  }

  // gather projections
  vector<string> projections;
  for (auto &att : outputSpec->getSchema()->getAtts()) {
    projections.push_back("[" + att.first + "]");
  }

  // run a simple scan-based selection (using the aliased schema)
  RegularSelection selectionOp(input, output, pred, projections);
  selectionOp.run();

  return output;
}

MyDB_TableReaderWriterPtr LogicalJoin ::execute(
    map<string, MyDB_TableReaderWriterPtr> &allTableReaderWriters,
    map<string, MyDB_BPlusTreeReaderWriterPtr> &allBPlusReaderWriters) {

  // execute children
  MyDB_TableReaderWriterPtr leftTable =
      leftInputOp->execute(allTableReaderWriters, allBPlusReaderWriters);
  MyDB_TableReaderWriterPtr rightTable =
      rightInputOp->execute(allTableReaderWriters, allBPlusReaderWriters);

  // buffer manager is shared across the query
  MyDB_BufferManagerPtr bufferMgr = leftTable->getBufferMgr();

  // combine join predicates
  string finalSelectionPredicate = "bool[true]";
  if (!outputSelectionPredicate.empty()) {
    finalSelectionPredicate = outputSelectionPredicate[0]->toString();
    for (size_t i = 1; i < outputSelectionPredicate.size(); i++) {
      finalSelectionPredicate = "&& (" + finalSelectionPredicate + ", " +
                                outputSelectionPredicate[i]->toString() + ")";
    }
  }

  // gather projections
  vector<string> projections;
  for (auto &att : outputSpec->getSchema()->getAtts()) {
    projections.push_back("[" + att.first + "]");
  }

  // pull out equality checks from the join predicate
  // We need to ensure that the first element belongs to the left table's schema
  // and the second element belongs to the right table's schema
  vector<pair<string, string>> equalityChecks;
  pair<string, string> equalityCheck;

  // Helper to check if an attribute belongs to a table's schema
  auto belongsToTable = [](const string &attr,
                           MyDB_TableReaderWriterPtr table) -> bool {
    for (auto &a : table->getTable()->getSchema()->getAtts()) {
      if (attr.find("[" + a.first + "]") != string::npos ||
          attr == "[" + a.first + "]") {
        return true;
      }
    }
    return false;
  };

  function<void(ExprTreePtr)> addEqualities = [&](ExprTreePtr expr) {
    if (expr == nullptr) {
      return;
    }
    if (expr->isEq()) {
      string lhs = expr->getLHS()->toString();
      string rhs = expr->getRHS()->toString();

      // Determine which attribute belongs to which table
      bool lhsInLeft = belongsToTable(lhs, leftTable);
      bool rhsInLeft = belongsToTable(rhs, leftTable);

      if (lhsInLeft && !rhsInLeft) {
        // lhs is from left table, rhs is from right table
        equalityChecks.push_back(make_pair(lhs, rhs));
      } else if (!lhsInLeft && rhsInLeft) {
        // rhs is from left table, lhs is from right table - swap them
        equalityChecks.push_back(make_pair(rhs, lhs));
      } else {
        // Both from same table or couldn't determine - keep original order
        equalityChecks.push_back(make_pair(lhs, rhs));
      }

      if (equalityChecks.size() == 1) {
        equalityCheck = equalityChecks[0];
      }
    }
    // We do NOT recurse into children (LHS, RHS, Child).
    // Join predicates for Hash/Merge join must be top-level equalities in the
    // CNF list. Recursing into NOT() or OR() would incorrectly treat
    // conditional/negated equalities as join keys.
  };
  for (auto &pred : outputSelectionPredicate) {
    addEqualities(pred);
  }

  string leftSelectionPredicate = "bool[true]";
  string rightSelectionPredicate = "bool[true]";

  MyDB_TableReaderWriterPtr output =
      make_shared<MyDB_TableReaderWriter>(outputSpec, bufferMgr);

  // choose join algorithm
  int smaller = min(leftTable->getNumPages(), rightTable->getNumPages());
  bool useSortMerge =
      !equalityChecks.empty() && smaller > bufferMgr->getNumPages() / 2;

  if (useSortMerge) {
    SortMergeJoin joinOp(leftTable, rightTable, output, finalSelectionPredicate,
                         projections, equalityCheck, leftSelectionPredicate,
                         rightSelectionPredicate);
    joinOp.run();
  } else {
    ScanJoin joinOp(leftTable, rightTable, output, finalSelectionPredicate,
                    projections, equalityChecks, leftSelectionPredicate,
                    rightSelectionPredicate);
    joinOp.run();
  }

  // clean up temp children
  bufferMgr->killTable(leftTable->getTable());
  bufferMgr->killTable(rightTable->getTable());

  return output;
}

#endif
