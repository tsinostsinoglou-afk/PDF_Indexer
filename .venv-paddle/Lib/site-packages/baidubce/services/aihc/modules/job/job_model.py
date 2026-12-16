# Copyright (c) 2014 Baidu.com, Inc. All Rights Reserved
#
# Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file
# except in compliance with the License. You may obtain a copy of the License at
#
# http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software distributed under the
# License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND,
# either express or implied. See the License for the specific language governing permissions
# and limitations under the License.

"""
AIHC job model module.
"""

from typing import Optional


class Label(dict):
    """
    训练任务标签
    """

    def __init__(self, key: str, value: str):
        """
        初始化训练任务标签

        Args:
            key: 标签键
            value: 标签值
        """
        super(Label, self).__init__()
        self["key"] = key
        self["value"] = value


class Tag(dict):
    """
    训练任务资源标签
    """

    def __init__(self, tagKey: str, tagValue: str):
        """
        初始化训练任务资源标签

        Args:
            tagKey: 资源标签键
            tagValue: 资源标签值
        """
        super(Tag, self).__init__()
        self["tagKey"] = tagKey
        self["tagValue"] = tagValue


class Joblist(dict):
    """
    需要停止的训练任务项。
    """

    def __init__(self, jobId: str):
        """
        初始化待停止的训练任务项

        Args:
            jobId: 训练任务的唯一标识（Job ID），不能为空。
                同一次批量停止请求中的 Job ID 不允许重复，最多传入 20 个任务。
        """
        super(Joblist, self).__init__()
        self["jobId"] = jobId


class Option(dict):
    """
    数据卷挂载选项信息
    """

    def __init__(
        self,
        readOnly: bool,
        datasetVersion: Optional[str] = None,
        cfsInstanceId: Optional[str] = None,
        cfsMountPoint: Optional[str] = None,
        pfsL3InstanceId: Optional[str] = None,
        pfsL3MountPoint: Optional[str] = None
    ):
        """
        初始化数据卷挂载选项

        Args:
            readOnly: 是否以只读模式挂载到容器中
            datasetVersion: 数据集版本，当type=dataset或public_dataset时，可以填入，默认最新数据集版本（可选）
            cfsInstanceId: CFS 实例 ID，type=cfs 时必填（可选）
            cfsMountPoint: CFS 挂载点域名，type=cfs 时必填，格式如cfs-xxx.lb-xxx.cfs.xx.baidubce.com（可选）
            pfsL3InstanceId: PFSl3 实例 ID，type=pfsl3 时必填（可选）
            pfsL3MountPoint: PFSl3 挂载点域名，type=pfsl3 时必填，格式如pfs-bjiTkxxSqQ.lb-58axxe99.pfs.bj.baidubce.com（可选）
        """
        super(Option, self).__init__()
        self["readOnly"] = readOnly
        if datasetVersion is not None:
            self["datasetVersion"] = datasetVersion
        if cfsInstanceId is not None:
            self["cfsInstanceId"] = cfsInstanceId
        if cfsMountPoint is not None:
            self["cfsMountPoint"] = cfsMountPoint
        if pfsL3InstanceId is not None:
            self["pfsL3InstanceId"] = pfsL3InstanceId
        if pfsL3MountPoint is not None:
            self["pfsL3MountPoint"] = pfsL3MountPoint


class Datasource(dict):
    """
    训练任务数据源配置
    支持类型：pfs/hostpath/dataset/bos/cfs/pfsl3
    """

    def __init__(
        self,
        type: str,
        name: str,
        mountPath: str,
        sourcePath: Optional[str] = None,
        options: Optional[dict] = None,
        id: Optional[str] = None
    ):
        """
        初始化数据源配置

        Args:
            type: 数据源类型，枚举值：pfs/hostpath/dataset/bos/cfs/pfsl3
            name: 数据源名称（pfs类型时为实例id，bos类型可为空）
            mountPath: 容器内挂载路径
            sourcePath: 源路径（pfs时为存储路径，hostpath时为宿主机路径）（可选）
            options: 数据源参数（可选）
            id: 数据集 ID，type=dataset或public_dataset时必填，其他类型无需填写（可选）
        """
        super(Datasource, self).__init__()
        self["type"] = type
        self["name"] = name
        self["mountPath"] = mountPath
        if sourcePath is not None:
            self["sourcePath"] = sourcePath
        if options is not None:
            self["options"] = options
        if id is not None:
            self["id"] = id


class TensorboardConfig(dict):
    """
    TensorBoard 相关配置
    """

    def __init__(
        self,
        enable: Optional[bool] = None,
        logPath: Optional[str] = None,
        datasourceType: Optional[str] = None,
        datasourceName: Optional[str] = None,
        disableAutoAddJobID: Optional[bool] = None
    ):
        """
        初始化 TensorBoard 配置

        Args:
            enable: 是否开启Tensorboard（可选）
            logPath: 训练任务Tensorboard日志（可选）
            datasourceType: enable=true 时必填，TensorBoard 日志源的数据源类型，当前支持pfs、bos（可选）
            datasourceName: enable=true 时必填，数据源实例标识。pfs 填 pfsId；bos 填 bos桶名（可选）
            disableAutoAddJobID: 是否禁止自动在 logPath 追加 jobId。默认false（自动追加）（可选）
        """
        super(TensorboardConfig, self).__init__()
        if enable is not None:
            self["enable"] = enable
        if logPath is not None:
            self["logPath"] = logPath
        if datasourceType is not None:
            self["datasourceType"] = datasourceType
        if datasourceName is not None:
            self["datasourceName"] = datasourceName
        if disableAutoAddJobID is not None:
            self["disableAutoAddJobID"] = disableAutoAddJobID


class AlertConfig(dict):
    """
    告警相关配置
    """

    def __init__(
        self,
        alertIds: Optional[list] = None,
        instanceId: Optional[str] = None,
        alertName: Optional[str] = None,
        alertItems: Optional[list] = None,
        for_: Optional[str] = None,  # 使用for_避免关键字冲突
        description: Optional[str] = None,
        notifyRuleId: Optional[str] = None,
        severity: Optional[str] = None,
    ):
        """
        初始化告警配置

        Args:
            alertIds: 告警 ID 列表，元素为字符串（可选）
            instanceId: Cprom 监控实例 ID（可选）
            alertName: 告警名称（可选）
            alertItems: 告警项列表，元素为字符串（可选）
            for_: 告警持续时间，对应请求字段 for（可选）
            description: 告警描述（可选）
            notifyRuleId: 通知规则 ID（可选）
            severity: 告警级别（可选）
        """
        super(AlertConfig, self).__init__()
        if alertIds is not None:
            self["alertIds"] = alertIds
        if instanceId is not None:
            self["instanceId"] = instanceId
        if alertName is not None:
            self["alertName"] = alertName
        if alertItems is not None:
            self["alertItems"] = alertItems
        if for_ is not None:
            self["for"] = for_  # 映射到保留字"for"
        if description is not None:
            self["description"] = description
        if notifyRuleId is not None:
            self["notifyRuleId"] = notifyRuleId
        if severity is not None:
            self["severity"] = severity


class AdvancedSettings(dict):
    """
    Ray 任务高级参数配置
    """

    def __init__(
        self,
        runtimeEnv: Optional[str] = None,
        submitterBackoffLimit: Optional[int] = None,
        redisInstanceId: Optional[str] = None,
        redisUsername: Optional[str] = None,
        redisPassword: Optional[str] = None,
    ):
        """
        初始化高级参数配置

                Args:
                    runtimeEnv: 任务运行时环境声明（可选）
                    submitterBackoffLimit: RayJob Submitter 实例的最大重试次数，默认值为 0；开启 Head 节点容错（即已配置百度智能云云数据库
                    Redis 实例）时，该值须大于 0（可选）
                    redisInstanceId: 百度智能云云数据库 Redis 实例 ID，须与任务所使用的资源池处于同一 VPC 网络内（可选）
                    redisUsername: 账号名称，须有读写权限，默认账号为 default（可选）
                    redisPassword: 实例的登录密码（可选）
                """
        super(AdvancedSettings, self).__init__()
        if runtimeEnv is not None:
            self["runtimeEnv"] = runtimeEnv
        if submitterBackoffLimit is not None:
            self["submitterBackoffLimit"] = submitterBackoffLimit
        if redisInstanceId is not None:
            self["redisInstanceId"] = redisInstanceId
        if redisUsername is not None:
            self["redisUsername"] = redisUsername
        if redisPassword is not None:
            self["redisPassword"] = redisPassword


class PortConfigs(dict):
    """
    自定义监控监听端口配置
    """

    def __init__(
        self,
        portConfig: list,
        instanceId: Optional[str] = None,
        agentId: Optional[str] = None,
    ):
        """
        初始化监控监听端口配置

        Args:
                portConfig: 端口配置列表，OpenAPI 创建训练任务仅允许配置 1 组
                instanceId: Cprom 监控实例 ID。由服务端自动查询集群绑定的监控实例并填充，无需传入（传入也会被忽略）（可选）
                agentId: Cprom 监控代理 ID。由服务端自动查询集群绑定的监控实例并填充，无需传入（传入也会被忽略）（可选）
        """
        super(PortConfigs, self).__init__()
        self["portConfig"] = portConfig
        if instanceId is not None:
            self["instanceId"] = instanceId
        if agentId is not None:
            self["agentId"] = agentId


class PortConfig(dict):
    """
    单个端口配置
    """

    def __init__(
        self,
        containerPort: int,
        usage: str,
        path: Optional[str] = None,
    ):
        """
        初始化单个端口配置

        Args:
            containerPort: 容器内服务监听端口号，取值范围 1-29999 或 32768-65535；
                2222、6379、8265、9101、10000、10001、23456、52365 为系统保留端口，不可使用
            usage: 端口用途，当前仅支持 Metrics
            path: 端口请求路径，须以 / 开头，最长 1024 字符且不能包含空格；
                usage=Metrics 时默认值为 /metrics（可选）
        """
        super(PortConfig, self).__init__()
        self["containerPort"] = containerPort
        self["usage"] = usage
        if path is not None:
            self["path"] = path


class JobSpec(dict):
    """
    创建训练任务配置
    """

    def __init__(
        self,
        image,
        replicas,
        imageConfig: Optional[dict] = None,
        resources: Optional[list] = None,
        envs: Optional[list] = None,
        enableRDMA: Optional[bool] = None,
        hostNetwork: Optional[bool] = None
    ):
        """
        初始化训练任务配置

        Args:
            image: 镜像名称
            replicas: 副本数量
            imageConfig: 镜像配置（可选）
            resources: 资源配置列表（可选）
            envs: 环境变量列表（可选）
            enableRDMA: 是否启用 RDMA（可选）
            hostNetwork: 是否使用主机网络（可选）
        """
        super(JobSpec, self).__init__()
        self["image"] = image
        self["replicas"] = replicas
        if imageConfig is not None:
            self["imageConfig"] = imageConfig
        if resources is not None:
            self["resources"] = resources
        if envs is not None:
            self["envs"] = envs
        if enableRDMA is not None:
            self["enableRDMA"] = enableRDMA
        if hostNetwork is not None:
            self["hostNetwork"] = hostNetwork


class ImageConfig(dict):
    """
    任务镜像配置，仅私有镜像时需要配置。
    被创建训练任务接口引用。
    :param username: 私有镜像仓库用户名
    :param password: 私有镜像仓库密码
    """

    def __init__(self, username, password):
        """
        初始化镜像配置

        Args:
            username: 私有镜像仓库用户名
            password: 私有镜像仓库密码
        """
        super(ImageConfig, self).__init__()
        self["username"] = username
        self["password"] = password


class Resource(dict):
    """
    任务资源配置
    被如下接口引用：创建训练任务

    资源名称示例（具体以平台最新文档为准）：
    - baidu.com/a800_80g_cgpu：GPU型号（需按百度资源描述符填写）
    - cpu：CPU配额，单位核
    - memory：内存配额，单位GB
    - sharedMemory：共享内存配额，单位GB
    """

    def __init__(self, name: str, quantity: float):
        """
        初始化资源配置

        Args:
            name: 资源名称，示例值：
                - baidu.com/a800_80g_cgpu：GPU型号
                - cpu：CPU配额
                - memory：内存配额
                - sharedMemory：共享内存配额
            quantity: 资源量，float64类型
                示例：8（表示8核CPU/8GB内存等）
        """
        super(Resource, self).__init__()
        self["name"] = name
        self["quantity"] = quantity


class Env(dict):
    """
    环境变量信息，被创建训练任务、查询训练任务详情接口引用。
    Attributes:
        name: 环境变量名（可选）
        value: 环境变量值（可选）
    """

    def __init__(self, name=None, value=None):
        """
        初始化环境变量

        Args:
            name: 环境变量名（可选）
            value: 环境变量值（可选）
        """
        super(Env, self).__init__()
        if name is not None:
            self["name"] = name
        if value is not None:
            self["value"] = value
