"""Protect the LVUI interaction contract and the corresponding headless model."""
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class QuestionSheetCTestContract(unittest.TestCase):
    def test_input_and_dismissal_are_bound_to_the_model(self):
        view = (ROOT / "src/Views/UserQuestionsSheet.lvui").read_text()
        for binding in (
            "NativeQuestionBackend", "open: vm.open", "key: question.id",
            "key: option.id", "dismissOnEscape: true", "onCanceled: vm.decline",
            "onHovered: option.showPreview", "onFocused: option.showPreview",
            "onClick: option.clicked", "if (question.multiple)",
            "CheckBox(", "RadioButton(", "onEdited: question.editOther",
            "onEdited: question.editNotes", "onClick: vm.submit",
            "onClick: vm.skip", "onClick: vm.decline",
        ):
            self.assertIn(binding, view)
        self.assertEqual(view.count("onToggled: option.toggled"), 2)

    def test_native_model_exercises_drafts_previews_and_dismissal(self):
        source = (ROOT / "tests/native_question_view_model.cpp").read_text()
        for contract in (
            'answers.at("__proto__")', "rows.revision() == rowsRevision",
            'annotations.at("__proto__").preview.empty()', "model.hasWaiting.get()",
            'second->preview.get() == "<b>Native</b>"', "!first->active()",
            "model.submit()", "model.skip()", "model.decline()",
            "!model.open.get() && model.rows.get().empty()",
        ):
            self.assertIn(contract, source)
        cmake = (ROOT / "tests/CMakeTests.cmake").read_text()
        self.assertIn("iiMultimodalAgentNativeQuestionModelTests tests/native_question_view_model.cpp", cmake)
        self.assertIn("iiMultimodalAgent.native_question_model COMMAND iiMultimodalAgentNativeQuestionModelTests", cmake)
        self.assertIn("iiMultimodalAgent.question_sheet_ctest_contract", cmake)


if __name__ == "__main__":
    unittest.main()
