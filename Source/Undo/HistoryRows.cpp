// Source/Undo/HistoryRows.cpp

#include "Undo/HistoryRows.h"

#include <cstddef>

namespace
{
	// True when each step of the layout still has the parent it had. `history` has at least as many steps as the layout.
	bool AreLayoutParentsCurrent(const undo::UndoHistory& history, const undo::HistoryLayout& layout)
	{
		for (std::size_t step = 0; step < layout.m_Parents.size(); ++step)
		{
			if (layout.m_Parents[step] != history.m_Steps[step].m_Parent)
			{
				return false;
			}
		}

		return true;
	}

	// True when layout.m_Rows show `history`.
	bool IsLayoutCurrent(const undo::UndoHistory& history, const undo::HistoryLayout& layout)
	{
		const std::size_t layoutParentCount = layout.m_Parents.size();
		const std::size_t stepCount = history.m_Steps.size();

		if (layoutParentCount != stepCount ||
			layout.m_Current != history.m_Current ||
			layout.m_Saved != history.m_Saved)
		{
			return false;
		}

		return AreLayoutParentsCurrent(history, layout);
	}
}  // namespace

namespace undo
{
	u32 BuildHistoryRows(const UndoHistory& history, std::vector<HistoryRow>& rows)
	{
		const u32 stepCount = static_cast<u32>(history.m_Steps.size());
		rows.assign(stepCount, HistoryRow{});
		u32 columnCount = 1;

		// Parents have smaller indices than their children, and of the children of one step the oldest has the smallest:
		// one pass in creation order sees every parent first, and the oldest child of each before its siblings.
		for (u32 step = 0; step < stepCount; ++step)
		{
			HistoryRow& row = rows[stepCount - 1 - step];
			row.m_Step = step;
			row.m_IsCurrent = step == history.m_Current;
			row.m_IsSaved = step == history.m_Saved;
			const u32 parent = history.m_Steps[step].m_Parent;

			if (parent == NO_STEP)
			{
				continue; // the root: column 0
			}

			HistoryRow& parentRow = rows[stepCount - 1 - parent];
			row.m_Column = parentRow.m_IsColumnContinued ? columnCount++ : parentRow.m_Column;
			row.m_ParentColumn = parentRow.m_Column;
			parentRow.m_IsColumnContinued = true;
		}

		for (u32 step = history.m_Current; step != NO_STEP; step = history.m_Steps[step].m_Parent)
		{
			rows[stepCount - 1 - step].m_IsOnCurrentPath = true;
		}

		return columnCount;
	}

	bool RefreshHistoryRows(const UndoHistory& history, HistoryLayout& layout)
	{
		if (IsLayoutCurrent(history, layout))
		{
			return false;
		}

		layout.m_ColumnCount = BuildHistoryRows(history, layout.m_Rows);
		layout.m_Parents.clear();

		for (const UndoStep& step : history.m_Steps)
		{
			layout.m_Parents.push_back(step.m_Parent);
		}

		layout.m_Current = history.m_Current;
		layout.m_Saved = history.m_Saved;

		return true;
	}

	bool HasOnlyNewSteps(const UndoHistory& history, const HistoryLayout& layout)
	{
		if (history.m_Steps.size() <= layout.m_Parents.size())
		{
			return false;
		}

		return AreLayoutParentsCurrent(history, layout);
	}
} // namespace undo
