from dataclasses import dataclass, field
from typing import Dict, List, Optional


@dataclass
class Issue:
    level: str
    code: str
    message: str
    detail: Optional[str] = None

    def to_dict(self) -> Dict[str, Optional[str]]:
        return {
            "level": self.level,
            "code": self.code,
            "message": self.message,
            "detail": self.detail,
        }


@dataclass
class Report:
    issues: List[Issue] = field(default_factory=list)

    def error(self, code: str, message: str, detail: Optional[str] = None) -> None:
        self.issues.append(Issue("error", code, message, detail))

    def warn(self, code: str, message: str, detail: Optional[str] = None) -> None:
        self.issues.append(Issue("warning", code, message, detail))

    def info(self, code: str, message: str, detail: Optional[str] = None) -> None:
        self.issues.append(Issue("info", code, message, detail))

    @property
    def ok(self) -> bool:
        return not any(issue.level == "error" for issue in self.issues)

    def extend(self, other: "Report") -> None:
        self.issues.extend(other.issues)

    def to_dict(self) -> Dict[str, object]:
        return {
            "ok": self.ok,
            "errors": sum(1 for issue in self.issues if issue.level == "error"),
            "warnings": sum(1 for issue in self.issues if issue.level == "warning"),
            "issues": [issue.to_dict() for issue in self.issues],
        }
