"""Public runtime interface doubles for the shadow survey. No UE install or assets required."""

import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

import shadow_survey as survey


def vector(x, y, z, w=0):
    return SimpleNamespace(x=x, y=y, z=z, w=w)


def transform(x):
    return SimpleNamespace(translation=vector(x, 2, 3), rotation=vector(0, 0, 0, 1), scale3d=vector(-1, 2, 1))


class Component:
    def __init__(self, world, **properties):
        self.world = world
        self.properties = properties

    def get_editor_property(self, key):
        return self.properties[key]

    def get_owner(self):
        return self

    def get_class(self):
        return self

    def get_world(self):
        return self.world

    def get_name(self):
        return type(self).__name__

    def get_path_name(self):
        return "sample/" + self.get_name()

    def is_visible(self):
        return False

    def get_world_transform(self):
        return transform(10)

    def get_num_materials(self):
        return 0


class Light(Component):
    def get_forward_vector(self):
        return vector(1, 0, 0)


class Instances(Component):
    def get_instance_count(self):
        return 2

    def get_instance_transform(self, i, world_space):
        if not world_space:
            raise ValueError("Expected world space")
        return True, transform(40 + i)


class ShadowSurveyTest(unittest.TestCase):
    def setUp(self):
        self.world = SimpleNamespace(get_name=lambda: "sample")
        self.light = Light(self.world, light_function_material=None, contact_shadow_length=0.0)
        self.items = [
            Instances(self.world, hidden=True, cast_hidden_shadow=True, render_in_main_pass=False),
            Component(self.world, cast_shadow=False),
            Component(object()),
        ]
        self.ue = SimpleNamespace(
            PrimitiveComponent=Component,
            StaticMeshComponent=Instances,
            InstancedStaticMeshComponent=Instances,
            DirectionalLightComponent=Light,
            ObjectIterator=lambda cls: [self.light] if cls is Light else self.items,
            SystemLibrary=SimpleNamespace(get_component_bounds=lambda c: (vector(10, 0, 2), vector(1, 1, 1), 2)),
        )
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.path = Path(tmp.name) / "survey"

    def test_hidden_and_other_primitives_in_current_world(self):
        result = survey.export_world(self.ue, self.world, self.path)
        self.assertEqual((result["components"], result["transforms"]), (2, 3))
        self.assertIsNone(result["lights"][0]["light_function_material"])
        self.assertNotIn("far_shadow_cascade_count", result["lights"][0])
        first, second = map(json.loads, (self.path / "groups.jsonl").read_text().splitlines())
        self.assertTrue(first["owner_hidden"] and first["cast_hidden_shadow"])
        self.assertFalse(first["render_in_main_pass"])
        self.assertFalse(second["cast_shadow"])
        self.assertEqual(second["begin"], 2)
        data = (self.path / "placement.bin").read_bytes()
        self.assertEqual(len(data), 3 * 52)
        self.assertEqual([v[0] for v in survey.TRANSFORM.iter_unpack(data)], [40, 41, 10])
        self.assertEqual(survey.TRANSFORM.unpack_from(data)[-3:], (-1, 2, 1))
        with self.assertRaises(FileExistsError):
            survey.export_world(self.ue, self.world, self.path)

    def test_partial_transform_is_discarded_and_report_rejected(self):
        self.items[0].get_instance_transform = lambda i, world_space: None if i else transform(100)
        with self.assertRaisesRegex(RuntimeError, "Incomplete"):
            survey.export_world(self.ue, self.world, self.path)
        self.assertEqual((self.path / "placement.bin").read_bytes(), survey._pack(transform(10)))
        self.assertEqual(json.loads((self.path / "groups.jsonl").read_text())["begin"], 0)
        self.assertEqual(len(json.loads((self.path / "summary.json").read_text())["errors"]), 1)

    def test_missing_sun_fails(self):
        self.light.world = None
        with self.assertRaisesRegex(RuntimeError, "Incomplete"):
            survey.export_world(self.ue, self.world, self.path)


if __name__ == "__main__":
    unittest.main()
